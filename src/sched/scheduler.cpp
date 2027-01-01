// clang-format off: the order of these includes matters
#include "../core/storage_accounting.hpp"
#include "ok/user/native_signal_config.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/audio/node.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/net/native_udp.hpp"
#include "ok/net/native_tcp_stream.hpp"
#include "ok/user/native_shared_files.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/process_work.hpp"
#include "ok/sched/idle_window.hpp"
#include "resource_drain.hpp"
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
#include <cstdlib>
#include "../fs/inotify.hpp"
#endif
#include "../ipc/mqueue.hpp"
#include "../smp/cpu_time.hpp"
#if defined(OK_NATIVE_SIGNAL_RUNTIME)
#include "../user/signals/private_signal_scheduler_relocation.hpp"
#endif
// clang-format on

namespace ok::sched
{
namespace
{
// The selector uses bits 0..32. The TCB keeps it unchanged for restarts.
constexpr u64 child_channel(ProcessId parent, u64 selector)
{
    static_assert(max_task_id < (u64{1} << 31));
    return (parent << 33) | selector;
}

bool process_has_runnable_thread(const ProcessControlBlock& process)
{
    for (const auto& thread : process.live_threads())
    {
        if (thread.state == ProcessState::runnable)
        {
            return true;
        }
    }
    return false;
}

bool process_allowed_on(const ProcessControlBlock& process, smp::CpuId cpu, ProcessId current)
{
    if (!process.can_run_on(cpu) || process.job_control().stopped)
    {
        return false;
    }
    if (process.state() == ProcessState::runnable)
    {
        return true;
    }
    if (process.state() == ProcessState::running)
    {
        return process.pid() == current || process_has_runnable_thread(process);
    }
    return false;
}

const ProcessControlBlock* next_runnable(
    ConstProcessRange processes,
    ProcessId current,
    smp::CpuId cpu,
    bool kernel_only
)
{
    const auto indices = processes.indices();
    usize start = 0;
    for (auto i : indices)
    {
        if (const auto* process = processes.at(i); process && process->pid() == current)
        {
            start = i + 1;
            break;
        }
    }

    // Highest priority first, with ties in slot order after the current process.
    const ProcessControlBlock* best = nullptr;
    for (auto part : {indices.from(start), indices.before(start)})
    {
        for (auto i : part)
        {
            const auto* process = processes.at(i);
            if (!process || (kernel_only && process->execution() != ProcessExecution::kernel_thread)
                || !process_allowed_on(*process, cpu, current))
            {
                continue;
            }
            if (!best || process->priority() > best->priority())
            {
                best = process;
            }
        }
    }
    return best;
}

// A detached ticket can outlive its process. Embryos build the PCB outside the task lock.
bool live_wait_owner(const ProcessSlot& slot, ProcessId owner)
{
    return slot.state() == ProcessLifecycle::live && slot.pid.load(std::memory_order_acquire) == owner;
}

// Holds a slot's task lock unless this CPU holds it already: the scheduler's
// entry points take it, and the transitions they share run inside them.
class TaskHold final
{
public:
    explicit TaskHold(ProcessSlot& slot)
        : slot_(slot)
        , taken_(!slot.task.owned_by_current_cpu())
    {
        if (taken_)
        {
            slot_.task.lock();
        }
    }

    ~TaskHold()
    {
        if (taken_)
        {
            slot_.task.unlock();
        }
    }

    TaskHold(const TaskHold&) = delete;
    TaskHold& operator=(const TaskHold&) = delete;

private:
    ProcessSlot& slot_;
    bool taken_;
};

// Holds the task table unless this CPU holds it already: a group send holds
// it across its callbacks (spec 4.7), which may reach slot allocation or
// release.
class TableHold final
{
public:
    explicit TableHold(TaskTableLock& lock)
        : lock_(lock)
        , taken_(!lock.owned_by_current_cpu())
    {
        if (taken_)
        {
            lock_.lock();
        }
    }

    ~TableHold()
    {
        if (taken_)
        {
            lock_.unlock();
        }
    }

    TableHold(const TableHold&) = delete;
    TableHold& operator=(const TableHold&) = delete;

private:
    TaskTableLock& lock_;
    bool taken_;
};

// A thread the queue may hold: runnable, or blocked with a probe pending.
bool queue_admits_state(const ThreadControlBlock& thread)
{
    return thread.state == ProcessState::runnable || (thread.state == ProcessState::blocked && thread.probe);
}

bool is_idle_process(const ProcessControlBlock& process)
{
    return process.name() == "idle";
}

bool process_counts_as_cpu_work(const ProcessControlBlock& process)
{
    return process.cpu_accounting() == ProcessCpuAccounting::accounted && !is_idle_process(process);
}
} // namespace

ProcessControlBlock::ProcessControlBlock(ProcessId pid, std::string_view name, bool background)
    : pid_(pid)
    , group_{.id = pid}
    , session_{.id = pid}
    , background_(background)
{
    static_cast<void>(name_.assign(name));
}

Result<ProcessId> RoundRobinPolicy::pick_next(ConstProcessRange processes, ProcessId current, smp::CpuId cpu)
{
    if (processes.empty())
    {
        return Status::not_found("no processes available");
    }

    if (const auto* best = next_runnable(processes, current, cpu, false))
    {
        return best->pid();
    }
    return Status::would_block("no runnable process");
}

Result<ProcessId> SchedulerState::create_process(std::string_view name, arch::CpuContext initial_context)
{
    smp::check_bkl("SchedulerState::create_process");
    if (next_task_id_ > max_task_id)
    {
        return Status::overflow("process or thread identity exhausted");
    }
    auto result = create_process_with_pid(next_task_id_, name, initial_context);
    if (result)
    {
        ++next_task_id_;
    }
    return result;
}

Result<ProcessId> SchedulerState::create_process_with_pid(
    ProcessId pid,
    std::string_view name,
    arch::CpuContext initial_context
)
{
    auto slot = prepare_process(pid, name, initial_context);
    if (!slot)
    {
        return slot.status();
    }
    const TableHold table{task_table_};
    publish_slot(*slot.value(), pid);
    published_id_.store(pid, std::memory_order_relaxed);
    ++created_processes_;
    return pid;
}

Result<ProcessSlot*> SchedulerState::prepare_process(
    ProcessId pid,
    std::string_view name,
    arch::CpuContext initial_context,
    ProcessResources* parent
)
{
    smp::check_bkl("SchedulerState::prepare_process");
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    FixedString<max_process_name> validated_name;
    if (auto status = validated_name.assign(name); !status.ok())
    {
        return status;
    }
    if (!pid || pid > max_task_id || slot_of(pid))
    {
        return Status::invalid_argument("process identity is unavailable");
    }
    auto* slot = claim_process_slot();
    if (!slot)
    {
        return Status::overflow("process table capacity exceeded");
    }
    // Built in place: the slot is an embryo, so nothing else reaches its PCB.
    if (auto status = allocate_block(*slot, pid, validated_name.view()); !status)
    {
        release_process_slot(*slot);
        return status;
    }
    auto& process = slot->block();
    process.children_.bind(children_);
    process.task_lock_ = &slot->task;
    process.retirement_ = retirement_;
    process.process_slot_ = static_cast<u16>(slot - slots_.data());
    process.start_ns_ = accounting_now();
    process.leader() = ThreadControlBlock{
        .tid = process.pid(),
        .owner = process.pid(),
        .state = ProcessState::created,
        .context = initial_context,
        .slot_state = ThreadSlotState::live,
    };
    process.update_slot(process.leader());
    for (auto& mask : slot->thread_affinity)
    {
        mask.store(cpu_affinity_any, std::memory_order_relaxed);
    }
    // A reused slot starts unplaced and unflagged.
    for (auto& word : slot->on_cpu)
    {
        word.store(no_cpu, std::memory_order_relaxed);
    }
    for (auto& word : slot->queued_cpu)
    {
        word.store(no_cpu, std::memory_order_relaxed);
    }
    slot->run_flags.store(0, std::memory_order_relaxed);
    slot->affinity.store(cpu_affinity_any, std::memory_order_relaxed);
    slot->transition = GroupTransition::none;
    slot->transition_tid = 0;
    slot->exit_request = {};
    if (!parent)
    {
        initialize_resources(process.resources());
    }
    return slot;
}

Result<ProcessId> SchedulerState::create_init_process(arch::CpuContext initial_context)
{
    smp::check_bkl("SchedulerState::create_init_process");
    if (initial_context.mode != arch::PrivilegeMode::user)
    {
        return Status::invalid_argument("init requires user execution");
    }
    auto pid = create_process_with_pid(user_init_pid, "init", initial_context);
    if (!pid)
    {
        return pid.status();
    }
    auto* process = find(pid.value());
    process->set_execution(ProcessExecution::user_process);
    process->set_address_space_id(next_address_space_id_++);
    if (auto status = console_input_.bind_manager(pid.value()); !status)
    {
        return status;
    }
    return pid.value();
}

Result<ProcessId> SchedulerState::create_user_process(std::string_view name, arch::CpuContext initial_context)
{
    smp::check_bkl("SchedulerState::create_user_process");
    auto pid = create_process(name, initial_context);
    if (!pid)
    {
        return pid.status();
    }
    auto* process = find(pid.value());
    if (process == nullptr)
    {
        return Status::fault("created user process is not visible");
    }
    process->set_execution(ProcessExecution::user_process);
    process->set_address_space_id(next_address_space_id_++);
    return pid.value();
}

Result<ProcessId> SchedulerState::create_background_process(std::string_view name, arch::CpuContext initial_context)
{
    smp::check_bkl("SchedulerState::create_background_process");
    auto pid = create_process(name, initial_context);
    if (!pid)
    {
        return pid.status();
    }
    auto* process = find(pid.value());
    if (process == nullptr)
    {
        return Status::fault("background process is not visible");
    }
    process->set_background(true);
    if (auto status = set_runnable(pid.value()); !status.ok())
    {
        return status;
    }
    return pid.value();
}

Result<ThreadId> SchedulerState::create_thread(ProcessId pid, arch::CpuContext initial_context)
{
    smp::check_bkl("SchedulerState::create_thread");
    // Generic kernel/model threads have no native entry resources to prepare.
    return create_thread_prepared(pid, initial_context, [](ThreadControlBlock&) { return Status::success(); });
}

// Only a watched departure needs tty. Re-enter in rank order and keep
// tty through the mutation so a new watch cannot slip in after revocation.
struct SchedulerState::PtyDeparture
{
    PtyNotification notice;
    std::optional<TtyLock::Guard> tty;

    template <typename Hold, typename Resource>
    void prepare(
        SchedulerState& scheduler,
        const ProcessControlBlock& process,
        std::optional<Hold>& hold,
        Resource& resource
    )
    {
        if (!scheduler.pty_field_.watches(process.process_group_id()))
        {
            return;
        }
        hold.reset();
        tty.emplace(scheduler.tty_lock_);
        scheduler.leave_pty_group(process, notice);
        hold.emplace(resource);
    }
};

Result<usize> SchedulerState::exit_thread(ProcessId pid, ThreadId tid, smp::CpuId cpu)
{
    smp::check_bkl("SchedulerState::exit_thread");
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("thread retirement CPU is invalid");
    }
    auto* process = find(pid);
    auto* thread = find_thread(pid, tid);
    if (!process || !thread)
    {
        return Status::not_found("thread retirement identity not found");
    }
    {
        PtyDeparture departure;
        auto& slot = task_slot(*process);
        std::optional<TaskHold> hold{std::in_place, slot};
        if (process->departed() || thread->state == ProcessState::exited)
        {
            return Status::already_exists("thread is already retired");
        }
        if (thread_running_on_other_cpu(*thread, cpu))
        {
            return Status::busy("thread is owned by another CPU");
        }
        if (thread->entry_stack.pool || thread->kernel_stack_top)
        {
            return Status::busy("thread-owned kernel stack must be retired first");
        }
        if (pty_field_.watches(process->process_group_id()) && process->live_threads().size() == 1)
        {
            departure.prepare(*this, *process, hold, slot);
            if (thread_running_on_other_cpu(*thread, cpu))
            {
                return Status::busy("thread selected during retirement");
            }
        }
        thread->wait_registration.cancel();
        request_wait_review(review_owners);
        thread->native_deadline.cancel();
        forget_wait_deadline_locked(process->thread_index(*thread));
        thread->syscall_pending = false;
        thread->native_active = false;
        thread->wait_reason = ThreadWaitReason::none;
        thread->wait_key = 0;
        thread->probe = false;
        thread->state = ProcessState::exited;
        thread->slot_state = ThreadSlotState::exited;
        process->update_slot(*thread);
        forget_queued_locked(slot, *thread);
    }
    release_wait_links(*process, *thread);
    if (cpu_slots_[cpu].pid == pid && cpu_slots_[cpu].tid == tid)
    {
        vacate_cpu_slot(cpu);
    }
    const usize live = process->live_count();
    thread->console_wait_epoch = 0;
    // The last thread's exit is Linux group_dead: disassociate_ctty(1) runs
    // before the lease retires, as in finish_process.
    if (!live)
    {
        process->retire_identity();
        hangup_exiting_leader(*process);
        retire_console_process(pid);
    }
    return live;
}

Result<ProcessId> SchedulerState::spawn(ScheduleRequest request)
{
    if (request.name.empty())
    {
        return Status::invalid_argument("scheduled process name is empty");
    }
    if (request.priority > scheduler_max_priority)
    {
        return Status::invalid_argument("scheduled process priority is out of range");
    }
    if ((request.cpu_affinity_mask & configured_cpu_mask()) == 0)
    {
        return Status::invalid_argument("scheduled process CPU affinity has no configured CPU");
    }

    auto process = request.background ? create_background_process(request.name, request.initial_context)
                                      : create_process(request.name, request.initial_context);
    if (!process)
    {
        return process.status();
    }
    if (!request.background)
    {
        if (auto status = set_runnable(process.value()); !status.ok())
        {
            static_cast<void>(kill_process(process.value()));
            return status;
        }
    }
    if (auto status = set_credentials(process.value(), request.credentials); !status.ok())
    {
        static_cast<void>(kill_process(process.value()));
        return status;
    }
    if (auto status = set_priority(process.value(), request.priority); !status.ok())
    {
        static_cast<void>(kill_process(process.value()));
        return status;
    }
    if (auto status = set_cpu_affinity(process.value(), request.cpu_affinity_mask); !status.ok())
    {
        static_cast<void>(kill_process(process.value()));
        return status;
    }
    if (auto status = set_cpu_accounting(process.value(), request.cpu_accounting); !status.ok())
    {
        static_cast<void>(kill_process(process.value()));
        return status;
    }
    return process.value();
}

Status SchedulerState::set_credentials(ProcessId pid, user::Credentials credentials)
{
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    process->set_credentials(credentials);
    return Status::success();
}

Status SchedulerState::set_priority(ProcessId pid, u8 priority)
{
    if (priority > scheduler_max_priority)
    {
        return Status::invalid_argument("process priority is out of range");
    }
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    process->set_priority(priority);
    for (auto& thread : process->thread_records())
    {
        thread.priority = priority;
    }
    post_group_work(*process);
    return Status::success();
}

Status SchedulerState::set_cpu_affinity(ProcessId pid, u16 cpu_affinity_mask)
{
    const auto valid_mask = configured_cpu_mask();
    const auto effective_mask = static_cast<u16>(cpu_affinity_mask & valid_mask);
    if (effective_mask == 0)
    {
        return Status::invalid_argument("CPU affinity mask has no configured CPU");
    }
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    auto& slot = task_slot(*process);
    TaskHold hold{slot};
    process->set_cpu_affinity_mask(effective_mask);
    slot.affinity.store(effective_mask, std::memory_order_release);
    post_group_work(*process);
    return Status::success();
}

Status SchedulerState::set_cpu_accounting(ProcessId pid, ProcessCpuAccounting accounting)
{
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    process->set_cpu_accounting(accounting);
    return Status::success();
}

Status SchedulerState::kill_process(ProcessId pid)
{
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    if (!process->departed())
    {
        if (auto status = exit_process(pid, -1); !status.ok())
        {
            return status;
        }
    }
    return reap_process(pid);
}

Status SchedulerState::configure_cpus(usize cpu_count)
{
    if (cpu_count == 0)
    {
        return Status::invalid_argument("scheduler cpu count must be non-zero");
    }
    if (cpu_count > smp::max_cpus)
    {
        return Status::overflow("scheduler cpu capacity exceeded");
    }
    // Every CPU slot is vacated (its pin dropped) before the count changes.
    for (usize cpu = 0; cpu < cpu_slots_.size(); ++cpu)
    {
        if (cpu_slots_[cpu].occupied() || cpu_slots_[cpu].process)
        {
            vacate_cpu_slot(cpu);
        }
    }
    cpu_count_ = cpu_count;
    for (auto slot_index : occupied_slots())
    {
        auto& slot = slots_[slot_index];
        if (!slot.visible())
        {
            continue;
        }
        TaskHold hold{slot};
        for (auto& thread : slot.block().thread_records())
        {
            set_on_cpu_locked(slot, thread, no_cpu);
        }
    }
    online_cpus_.store(online_cpus() & configured_cpu_mask(), std::memory_order_release);
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        run_queues_.get(cpu).set_closed(!cpu_online(cpu));
    }
    // Entries of removed CPUs are placed again; a stale one is dropped here.
    for (auto cpu = static_cast<smp::CpuId>(cpu_count_); cpu < smp::max_cpus; ++cpu)
    {
        drain_queue(cpu);
    }
    return Status::success();
}

Status SchedulerState::set_online_cpus(u32 mask)
{
    if ((mask & 1u) == 0)
    {
        return Status::invalid_argument("the boot CPU must stay online");
    }
    if ((mask & ~static_cast<u32>(configured_cpu_mask())) != 0)
    {
        return Status::invalid_argument("online CPU is not configured");
    }
    online_cpus_.store(mask, std::memory_order_release);
    // An offline CPU's queue refuses pushes; entries already there stay.
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        run_queues_.get(cpu).set_closed(!cpu_online(cpu));
    }
    return Status::success();
}

Status SchedulerState::offline_cpu(smp::CpuId cpu)
{
    if (cpu == 0)
    {
        return Status::invalid_argument("the boot CPU must stay online");
    }
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("offline CPU is not configured");
    }
    // A process mask is kernel placement policy: it must keep an online CPU.
    // Thread masks do not refuse; such a thread's affinity breaks instead.
    // Under the hotplug turn, without the kernel lock (WP7b): the task table
    // keeps the visible slots in place, and each process mask is read from
    // its slot's mirror (stored under the task lock).
    const u32 remaining = online_cpus() & ~(1u << cpu);
    {
        const TableHold table{task_table_};
        for (auto slot_index : occupied_slots())
        {
            const auto& slot = slots_[slot_index];
            if (!slot.visible() || slot.state() == ProcessLifecycle::zombie)
            {
                continue;
            }
            if ((slot.affinity.load(std::memory_order_acquire) & remaining) == 0)
            {
                return Status::busy("a process allows no other online CPU");
            }
        }
        // Stored before the table is released: the slots it checked stay put.
        online_cpus_.store(remaining, std::memory_order_seq_cst);
    }
    // The closed queue refuses new entries. Each remaining entry is popped
    // once and placed again on an online queue; one whose thread no longer
    // names this queue is stale and dropped. A thread none of whose CPUs
    // stays online gets its affinity broken there.
    run_queues_.get(cpu).set_closed(true);
    drain_queue(cpu);
    return Status::success();
}

void SchedulerState::drain_queue(smp::CpuId cpu)
{
    auto& queue = run_queues_.get(cpu);
    while (const auto handle = queue.pop())
    {
        if (!handle->valid() || handle->index >= max_thread_slots)
        {
            continue;
        }
        auto& slot = slots_[handle->index / max_threads_per_process];
        smp::CpuId placed = no_cpu;
        {
            TaskHold hold{slot};
            if (!slot.visible())
            {
                continue;
            }
            auto* const stored = slot.block().stored_slot(handle->index % max_threads_per_process);
            if (!stored)
            {
                continue;
            }
            auto& thread = *stored;
            if (thread.slot_state == ThreadSlotState::free || thread.tid != handle->tid || thread.queued_cpu != cpu
                || thread.queue_sequence != handle->sequence)
            {
                continue;
            }
            set_queued_locked(slot, thread, no_cpu);
            if (thread.on_cpu == no_cpu)
            {
                placed = enqueue_locked(slot, thread, true);
            }
        }
        notify_cpu(placed);
    }
}

Status SchedulerState::online_cpu(smp::CpuId cpu)
{
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("online CPU is not configured");
    }
    online_cpus_.store(online_cpus() | (1u << cpu), std::memory_order_release);
    run_queues_.get(cpu).set_closed(false);
    return Status::success();
}

Status SchedulerState::enqueue_thread(ProcessId pid, ThreadId tid)
{
    smp::check_bkl("SchedulerState::enqueue_thread");
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    auto* process = find(pid);
    auto* thread = find_thread(pid, tid);
    if (!process || !thread)
    {
        return Status::not_found("queued thread not found");
    }
    auto& slot = task_slot(*process);
    smp::CpuId placed = no_cpu;
    {
        TaskHold hold{slot};
        if (thread->on_cpu != no_cpu)
        {
            return Status::success();
        }
        // A probed blocked thread may be queued too (its resume re-evaluates).
        if (!queue_admits_state(*thread) || process->state() == ProcessState::zombie
            || process->state() == ProcessState::exited)
        {
            return Status::invalid_argument("only a runnable or probed thread can be queued");
        }
        // A stopped process is never queued; continue_process queues it.
        if (process->job_.stopped)
        {
            return Status::invalid_argument("a stopped process is not queued");
        }
        if (thread->queued_cpu != no_cpu)
        {
            return Status::success();
        }
        placed = enqueue_locked(slot, *thread, true);
        if (placed == no_cpu)
        {
            return Status::overflow("no run queue accepted the thread");
        }
    }
    notify_cpu(placed);
    return Status::success();
}

smp::CpuId SchedulerState::select_cpu(ProcessControlBlock& process, ThreadControlBlock& thread)
{
    // Last allowed CPU gone offline: the thread mask resets (broken affinity).
    static_cast<void>(repair_affinity(process, thread));
    return select_from(thread, effective_affinity(process, thread) & online_cpus());
}

smp::CpuId SchedulerState::select_from(const ThreadControlBlock& thread, u32 allowed) const
{
    // A thread that never ran has no cache to return to.
    if (thread.dispatch_count != 0 && thread.last_cpu < smp::max_cpus && (allowed & (1u << thread.last_cpu)) != 0)
    {
        return thread.last_cpu;
    }
    smp::CpuId best = no_cpu;
    usize shortest = 0;
    for (smp::CpuId cpu = 0; cpu < cpu_count_; ++cpu)
    {
        if ((allowed & (1u << cpu)) != 0)
        {
            // An idle peer may have no future tick on which to steal.
            if (const auto length = run_queues_.get(cpu).size();
                best == no_cpu || length < shortest || (length == shortest && cpu_idle(cpu) && !cpu_idle(best)))
            {
                best = cpu;
                shortest = length;
            }
        }
    }
    // Never an offline CPU: CPU 0 is always online. Only a process mask that
    // names no configured CPU gets here (thread masks were repaired above).
    return best != no_cpu ? best : 0;
}

smp::CpuId SchedulerState::spare_cpu(smp::CpuId last, u32 allowed) const
{
    // The flags share one cache line. A queue is looked at only where the CPU
    // reads idle: an earlier wake may have taken it already.
    const auto spare = [&](smp::CpuId cpu) { return cpu_idle(cpu) && run_queues_.get(cpu).size() == 0; };
    if ((allowed & ~(1u << last)) == 0 || spare(last))
    {
        return last;
    }
    // From the next id on, so that CPU 0 is not everyone's first choice.
    for (smp::CpuId step = 1; step < cpu_count_; ++step)
    {
        const usize next = usize{last} + step;
        const auto cpu = static_cast<smp::CpuId>(next < cpu_count_ ? next : next - cpu_count_);
        if ((allowed & (1u << cpu)) != 0 && spare(cpu))
        {
            return cpu;
        }
    }
    return last;
}

smp::CpuId SchedulerState::enqueue_locked(ProcessSlot& slot, ThreadControlBlock& thread, bool requeue, bool ipc)
{
    auto& process = slot.block();
    if (thread.queued_cpu != no_cpu || shutdown_admission_closed_)
    {
        return no_cpu;
    }
    // Kernel_thread records keep the Kernel::tick policy; an entry that is
    // only placed again keeps its queue whatever its process.
    if (!requeue && process.execution() != ProcessExecution::user_process)
    {
        return no_cpu;
    }
    if (thread.slot_state != ThreadSlotState::live || !may_queue(slot, thread) || process.state_ == ProcessState::zombie
        || process.state_ == ProcessState::exited || slot.state() != ProcessLifecycle::live)
    {
        return no_cpu;
    }
    static_cast<void>(repair_affinity(process, thread));
    u32 allowed = effective_affinity(process, thread) & online_cpus();
    auto handle = handle_of(process, thread);
    handle.sequence = ++thread.queue_sequence;
    if (thread.fair_slept_ns != 0)
    {
        const auto now = accounting_now();
        thread.fair_lag_ns =
            lag_after_sleep(thread.fair_lag_ns, now > thread.fair_slept_ns ? now - thread.fair_slept_ns : 0);
        if (thread.sharing != SharingPolicy::normal && thread.fair_lag_ns < 0)
        {
            thread.fair_lag_ns = 0;
        }
        thread.fair_slept_ns = 0;
    }
    const bool refill = handle.tid == audio::refill_tid.load(std::memory_order_relaxed);
    // A thread its CPU puts back after a slice stays there.
    const bool woken = !requeue && thread.on_cpu == no_cpu;
    for (;;)
    {
        auto cpu = select_from(thread, allowed);
        const bool handoff =
            ipc && thread.sharing == SharingPolicy::normal && cpu == smp::current_cpu() && cpu_slots_[cpu].occupied();
        if (woken && !handoff)
        {
            cpu = spare_cpu(cpu, allowed);
        }
        if (run_queues_.get(cpu)
                .push(thread.queue_node, handle, thread.fair_lag_ns, refill, handoff, accounting_clock_))
        {
            set_queued_locked(slot, thread, cpu);
            if (cpu != 0 && (allowed & 1) && thread.on_cpu == no_cpu)
            {
                smp::return_work[0].post();
            }
            return cpu;
        }
        // A closed queue (its CPU went offline meanwhile) or a full one.
        if (allowed == 0 || cpu == 0)
        {
            smp::count_check(smp::KernelCheck::queue, "no run queue accepted a runnable thread");
            return no_cpu;
        }
        allowed &= ~(1u << cpu);
    }
}

void SchedulerState::notify_cpu(smp::CpuId cpu)
{
    if (cpu >= smp::max_cpus)
    {
        return;
    }
    const bool advertised = smp::return_work[cpu].post_queue();
    const auto self = smp::current_cpu();
    if (cpu != self && self < smp::max_cpus)
    {
        smp::detail::owner_add(smp::evidence_cpus[self].remote_wakes);
    }
    if constexpr (smp::concurrent_locks)
    {
        // Waker side of the idle handshake: the push is visible before the
        // idle flag is read; the idle side fences between its store and its
        // queue loads.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        // A new placement interrupts a user turn. Never inspect a remote
        // CPU slot: only the owner may dereference its running thread.
        if (cpu == self
            || (!advertised && !idle_[cpu].load(std::memory_order_relaxed)
                && !(smp::cpu_record(cpu).user_generation.load(std::memory_order_acquire) & 1)))
        {
            return;
        }
        wake_requests_[cpu].store(1, std::memory_order_release);
        if (self < smp::max_cpus)
        {
            smp::detail::owner_add(smp::evidence_cpus[self].wake_ipis);
        }
        smp::send_ipi(cpu, smp::ipi_reschedule);
    }
}

void SchedulerState::set_queued_locked(ProcessSlot& slot, ThreadControlBlock& thread, smp::CpuId cpu)
{
    if (!slot.task.owned_by_current_cpu())
    {
        smp::count_check(smp::KernelCheck::queue, "queued_cpu written without the task lock");
    }
    thread.queued_cpu = cpu;
    if (const auto index = slot.block().slot_of(thread); index < max_threads_per_process)
    {
        slot.queued_cpu[index].store(cpu, std::memory_order_release);
    }
}

void SchedulerState::set_on_cpu_locked(ProcessSlot& slot, ThreadControlBlock& thread, smp::CpuId cpu)
{
    if (!slot.task.owned_by_current_cpu())
    {
        smp::count_check(smp::KernelCheck::queue, "on_cpu written without the task lock");
    }
    thread.on_cpu = cpu;
    if (const auto index = slot.block().slot_of(thread); index < max_threads_per_process)
    {
        slot.on_cpu[index].store(cpu, std::memory_order_release);
    }
}

bool SchedulerState::may_queue(const ProcessSlot& slot, const ThreadControlBlock& thread)
{
    // A frozen group runs only its claimer (spec 4.8); a pending exit is
    // admitted in any state, stopped or not, so that a thread applies it.
    const auto flags = slot.run_flags.load(std::memory_order_relaxed);
    if ((flags & static_cast<u32>(RunFlag::frozen)) != 0)
    {
        return false;
    }
    if ((flags & static_cast<u32>(RunFlag::pending_exit)) != 0)
    {
        return true;
    }
    return !thread.vfork_child && !slot.block().job_.stopped && queue_admits_state(thread);
}

bool SchedulerState::affinity_admits(const ProcessControlBlock& process, smp::CpuId cpu) const
{
    return process.can_run_on(cpu) || (cpu == 0 && (process.cpu_affinity_mask() & configured_cpu_mask()) == 0);
}

bool SchedulerState::thread_admits(
    const ProcessControlBlock& process,
    const ThreadControlBlock& thread,
    smp::CpuId cpu
) const
{
    if (cpu >= smp::max_cpus)
    {
        return false;
    }
    const u16 allowed = effective_affinity(process, thread);
    return (allowed & (1u << cpu)) != 0 || (cpu == 0 && (allowed & configured_cpu_mask()) == 0);
}

bool SchedulerState::repair_affinity(ProcessControlBlock& process, ThreadControlBlock& thread)
{
    const u16 allowed = effective_affinity(process, thread);
    // Only the thread mask breaks; a process mask keeps an online CPU (offline_cpu).
    const u32 online = online_cpus();
    if ((allowed & online) != 0 || thread_affinity(process, thread) == cpu_affinity_any
        || (process.cpu_affinity_mask() & online) == 0)
    {
        return false;
    }
    smp::CpuId first = 0;
    while (first + 1u < smp::max_cpus && (allowed & (1u << first)) == 0)
    {
        ++first;
    }
    store_thread_affinity(process, thread, cpu_affinity_any);
    // Threads of different processes break under different task locks.
    const decltype(affinity_lock_)::Guard ring(affinity_lock_);
    affinity_broken_[affinity_broken_total_ % affinity_broken_.size()] = {process.pid(), thread.tid, first};
    ++affinity_broken_total_;
    return true;
}

bool SchedulerState::single_threaded(const ProcessControlBlock& process)
{
    if (!in_table(process))
    {
        return process.live_count() == 1;
    }
    TaskHold hold{task_slot(process)};
    return process.live_count() == 1;
}

Status SchedulerState::set_thread_affinity(ProcessControlBlock& process, ThreadControlBlock& thread, u16 mask)
{
    if ((process.cpu_affinity_mask() & mask & online_cpus()) == 0)
    {
        return Status::invalid_argument("affinity names no online CPU the process allows");
    }
    // Under the task lock, where enqueue_locked reads and repairs it (spec 3.4).
    if (!in_table(process))
    {
        store_thread_affinity(process, thread, mask);
        return {};
    }
    smp::CpuId kick = no_cpu;
    {
        TaskHold hold{task_slot(process)};
        store_thread_affinity(process, thread, mask);
        const auto on = thread.on_cpu;
        if (on < smp::max_cpus && on != smp::current_cpu() && !(effective_affinity(process, thread) & (1u << on)))
        {
            kick = on;
        }
    }
    if (kick != no_cpu)
    {
        smp::send_ipi(kick, smp::ipi_kick);
    }
    return {};
}

ThreadControlBlock* SchedulerState::find_record(ThreadId tid)
{
    check_lookup("SchedulerState::find_record");
    auto index = directory_.lookup(tid);
    if (!index)
    {
        return nullptr;
    }
    auto& slot = slots_[*index / max_threads_per_process];
    TaskHold hold{slot};
    if (!slot.visible())
    {
        return nullptr;
    }
    auto& thread = slot.block().thread_slot(*index % max_threads_per_process);
    return thread.tid == tid && RecordedThreadSlot{}(thread.slot_state) ? &thread : nullptr;
}

bool SchedulerState::thread_runs(ThreadId tid) const
{
    const auto index = directory_.lookup(tid);
    if (!index)
    {
        return false;
    }
    const auto& slot = slots_[*index / max_threads_per_process];
    return slot.visible() && !slot.flagged(RunFlag::pending_exit)
           && slot.block().thread_slot(*index % max_threads_per_process).tid == tid;
}

ThreadControlBlock* SchedulerState::find_thread_by_tid(ThreadId tid)
{
    check_lookup("SchedulerState::find_thread_by_tid");
    const auto index = directory_.lookup(tid);
    if (!index)
    {
        return nullptr;
    }
    auto& slot = slots_[*index / max_threads_per_process];
    TaskHold hold{slot};
    if (!slot.visible() || slot.block().departed())
    {
        return nullptr;
    }
    auto& thread = slot.block().thread_slot(*index % max_threads_per_process);
    return thread.tid == tid && thread.slot_state == ThreadSlotState::live ? &thread : nullptr;
}

u64 SchedulerState::affinity_broken() const
{
    const decltype(affinity_lock_)::Guard ring(affinity_lock_);
    return affinity_broken_total_;
}

std::optional<AffinityBroken> SchedulerState::take_affinity_broken()
{
    const decltype(affinity_lock_)::Guard ring(affinity_lock_);
    if (affinity_broken_taken_ == affinity_broken_total_)
    {
        return std::nullopt;
    }
    // Older records than the ring holds are counted, not reported.
    if (affinity_broken_total_ - affinity_broken_taken_ > affinity_broken_.size())
    {
        affinity_broken_taken_ = affinity_broken_total_ - affinity_broken_.size();
    }
    return affinity_broken_[affinity_broken_taken_++ % affinity_broken_.size()];
}

Result<ProcessId> SchedulerState::schedule_kernel_thread_on_cpu(smp::CpuId cpu)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("scheduler cpu id out of range");
    }
    const auto* best = next_runnable(process_range(), current_pid(cpu), cpu, true);
    if (!best)
    {
        return Status::would_block("no runnable kernel thread");
    }
    return dispatch_selected(cpu, best->pid());
}

bool SchedulerState::eligible_on(ThreadHandle handle, smp::CpuId queue, smp::CpuId cpu) const
{
    const auto* thread = thread_at(handle);
    if (!thread)
    {
        return false;
    }
    const auto& slot = slots_[handle.index / max_threads_per_process];
    const auto& process = slot.block();
    // The victim's queue lock is held, so no task lock may be taken here.
    if (!slot.visible() || process.departed() || process.job_.stopped || slot.flagged(RunFlag::frozen))
    {
        return false;
    }
    return thread->queued_cpu == queue && thread->state == ProcessState::runnable && thread->on_cpu == no_cpu
           && thread_admits(process, *thread, cpu);
}

std::optional<ThreadRef> SchedulerState::dequeue_thread(smp::CpuId cpu)
{
    smp::check_bkl("SchedulerState::dequeue_thread");
    if (shutdown_admission_closed_ || !cpu_online(cpu))
    {
        return std::nullopt;
    }
    auto& own = run_queues_.get(cpu);
    // Bounded by the entries present on entry; moved entries never return here.
    for (auto budget = own.size(); budget != 0; --budget)
    {
        i64 lag{};
        const auto handle = own.pop(&lag, cpu_slots_[cpu].times.read().busy_ns);
        if (!handle)
        {
            break;
        }
        if (!handle->valid() || handle->index >= max_thread_slots)
        {
            continue;
        }
        auto& slot = slots_[handle->index / max_threads_per_process];
        smp::CpuId placed = no_cpu;
        std::optional<ThreadRef> taken{};
        {
            TaskHold hold{slot};
            if (!slot.visible())
            {
                continue;
            }
            auto* const stored = slot.block().stored_slot(handle->index % max_threads_per_process);
            if (!stored)
            {
                continue;
            }
            auto& thread = *stored;
            auto* process = &slot.block();
            if (thread.slot_state == ThreadSlotState::free || thread.tid != handle->tid || thread.queued_cpu != cpu
                || thread.queue_sequence != handle->sequence)
            {
                continue;
            }
            set_queued_locked(slot, thread, no_cpu);
            thread.fair_lag_ns = lag;
            if (thread.state != ProcessState::runnable || thread.on_cpu != no_cpu
                || process->state() == ProcessState::zombie || process->state() == ProcessState::exited
                || process->job_.stopped || slot.flagged(RunFlag::frozen))
            {
                continue;
            }
            if (!thread_admits(*process, thread, cpu))
            {
                placed = enqueue_locked(slot, thread, true);
            }
            else
            {
                taken = ThreadRef{thread.owner, thread.tid};
            }
        }
        notify_cpu(placed);
        if (taken)
        {
            return taken;
        }
    }
    // The own queue lock is released; victims are only try-locked.
    u32 tried = 1u << cpu;
    for (;;)
    {
        smp::CpuId victim = no_cpu;
        usize longest = 0;
        for (smp::CpuId other = 0; other < cpu_count_; ++other)
        {
            if (cpu_online(other) && (tried & (1u << other)) == 0)
            {
                if (const auto length = run_queues_.get(other).size(); length > longest)
                {
                    victim = other;
                    longest = length;
                }
            }
        }
        if (victim == no_cpu)
        {
            return std::nullopt;
        }
        tried |= 1u << victim;
        i64 lag{};
        const auto stolen = run_queues_.get(victim).try_take_first(
            [&](ThreadHandle handle) { return eligible_on(handle, victim, cpu); },
            &lag
        );
        if (stolen)
        {
            auto& slot = slots_[stolen->index / max_threads_per_process];
            TaskHold hold{slot};
            if (!slot.visible())
            {
                continue;
            }
            auto* const stored = slot.block().stored_slot(stolen->index % max_threads_per_process);
            if (!stored)
            {
                continue;
            }
            auto& thread = *stored;
            if (thread.tid != stolen->tid || thread.queued_cpu != victim || thread.queue_sequence != stolen->sequence)
            {
                continue;
            }
            set_queued_locked(slot, thread, no_cpu);
            thread.fair_lag_ns = lag;
            return ThreadRef{thread.owner, thread.tid};
        }
    }
}

bool SchedulerState::steal_eligible(ThreadHandle handle, smp::CpuId victim, smp::CpuId cpu) const
{
    // Lock-free loads only: the victim's queue lock is held, and the entry
    // is validated again under its task lock once taken.
    if (!handle.valid() || handle.index >= max_thread_slots || cpu >= smp::max_cpus)
    {
        return false;
    }
    const auto& slot = slots_[handle.index / max_threads_per_process];
    const auto index = handle.index % max_threads_per_process;
    if (slot.state() != ProcessLifecycle::live)
    {
        return false;
    }
    const auto flags = slot.run_flags.load(std::memory_order_acquire);
    if ((flags & static_cast<u32>(RunFlag::frozen)) != 0
        || ((flags & static_cast<u32>(RunFlag::stopped)) != 0
            && (flags & static_cast<u32>(RunFlag::pending_exit)) == 0))
    {
        return false;
    }
    if (slot.queued_cpu[index].load(std::memory_order_acquire) != victim
        || slot.on_cpu[index].load(std::memory_order_acquire) != no_cpu)
    {
        return false;
    }
    const u32 allowed =
        slot.affinity.load(std::memory_order_acquire) & slot.thread_affinity[index].load(std::memory_order_acquire);
    return (allowed & (1u << cpu)) != 0 || (cpu == 0 && (allowed & configured_cpu_mask()) == 0);
}

std::optional<SchedulerState::Picked> SchedulerState::pick(smp::CpuId cpu)
{
    if (!smp::rcu_check(smp::RcuCheck::transition, __func__))
    {
        return std::nullopt;
    }
    if (shutdown_admission_closed_ || cpu >= smp::max_cpus || !cpu_online(cpu) || cpu_slots_[cpu].occupied())
    {
        return std::nullopt;
    }
    auto& own = run_queues_.get(cpu);
    // Own pops are bounded by the entries present now (plus one that a push
    // may add meanwhile); each other online queue is tried once.
    usize budget = own.size() + 1;
    u32 tried = 1u << cpu;
    const u64 served = cpu_slots_[cpu].times.read().busy_ns;
    const u32 preferred = audio::refill_tid.load(std::memory_order_relaxed);
    for (;;)
    {
        std::optional<ThreadHandle> handle{};
        i64 lag{};
        smp::CpuId source = cpu;
        if (budget != 0)
        {
            --budget;
            handle = own.pop(&lag, served, preferred, std::exchange(cpu_slots_[cpu].parked, false));
            if (!handle)
            {
                budget = 0;
            }
        }
        if (!handle)
        {
            smp::CpuId victim = no_cpu;
            usize longest = 0;
            for (smp::CpuId other = 0; other < cpu_count_; ++other)
            {
                if (cpu_online(other) && (tried & (1u << other)) == 0)
                {
                    if (const auto length = run_queues_.get(other).size(); length > longest)
                    {
                        victim = other;
                        longest = length;
                    }
                }
            }
            if (victim == no_cpu)
            {
                return std::nullopt;
            }
            tried |= 1u << victim;
            source = victim;
            handle = run_queues_.get(victim).try_take_first(
                [&](ThreadHandle entry) { return steal_eligible(entry, victim, cpu); },
                &lag
            );
            if (!handle)
            {
                continue;
            }
        }
        if (!handle->valid() || handle->index >= max_thread_slots)
        {
            continue;
        }
        auto& slot = slots_[handle->index / max_threads_per_process];
        smp::CpuId placed = no_cpu;
        std::optional<Picked> picked{};
        {
            TaskGuard guard{slot};
            if (!slot.visible())
            {
                continue;
            }
            auto* const stored = slot.block().stored_slot(handle->index % max_threads_per_process);
            if (!stored)
            {
                continue;
            }
            auto& thread = *stored;
            // A reused slot holds another tid: the entry is stale.
            if (thread.slot_state == ThreadSlotState::free || thread.tid != handle->tid)
            {
                continue;
            }
            // An entry the thread no longer names is superseded; its field
            // belongs to the newer entry (one queued again on the same queue
            // after a forget carries a newer number).
            if (thread.queued_cpu != source || thread.queue_sequence != handle->sequence)
            {
                continue;
            }
            set_queued_locked(slot, thread, no_cpu);
            thread.fair_lag_ns = lag;
            if (thread.on_cpu != no_cpu)
            {
                smp::count_check(smp::KernelCheck::queue, "queued thread is on a CPU");
                continue;
            }
            const auto& process = slot.block();
            if (thread.slot_state != ThreadSlotState::live || !may_queue(slot, thread)
                || slot.state() != ProcessLifecycle::live || process.state_ == ProcessState::zombie
                || process.state_ == ProcessState::exited)
            {
                continue;
            }
            // A thread with no native context yet (between creation and its
            // image) keeps its place behind the others, as does one the
            // affinity no longer admits here.
            if (!thread.native_active || !thread_admits(process, thread, cpu))
            {
                thread.fair_lag_ns = 2 * fair_granule_ns;
                placed = enqueue_locked(slot, thread, true);
            }
            else
            {
                picked = Picked{{thread.owner, thread.tid}, thread.state == ProcessState::blocked};
                occupy_locked(cpu, slot, thread);
            }
        }
        notify_cpu(placed);
        if (picked)
        {
            if (preferred == handle->tid)
            {
                audio::refill_tid.store(0, std::memory_order_relaxed);
            }
            if (source != cpu)
            {
                smp::detail::owner_add(smp::evidence_cpus[cpu].steals);
            }
            if (picked->probed)
            {
                smp::detail::owner_add(smp::evidence_cpus[cpu].probes);
            }
            return picked;
        }
    }
}

u64 SchedulerState::account_user_mode(UserEntry entry, u64 last_trap)
{
    const auto id = smp::current_cpu();
    const auto& current = cpu_slots_[id];
    if (!current.thread || !current.process)
    {
        return 0;
    }
    // Leave task-lock contention outside the measured stretch.
    using Mode = smp::CpuTime::Mode;
    auto& cpu = smp::cpu_time[id];
    const auto clock = [this] { return accounting_now(); };
    const auto now = entry == UserEntry::begin ? 0 : cpu.transition(Mode::system, clock);
    TaskHold hold{task_slot(*current.process)};
    auto& thread = *current.thread;
    if (entry == UserEntry::begin)
    {
        thread.user_since_ns = cpu.transition(Mode::user, clock);
        return thread.user_since_ns;
    }
    // A refused re-entry cannot discard the preceding successful traps.
    const auto end = entry == UserEntry::trapped ? now : last_trap;
    if (thread.user_since_ns && end > thread.user_since_ns)
    {
        const auto elapsed = end - thread.user_since_ns;
        thread.user_ns += elapsed;
        current.process->user_ns_ += elapsed;
    }
    thread.user_since_ns = 0;
    return now;
}

// A thread alone on its CPU can stay in user mode for minutes without a trap.
// A stretch this long is no refused entry, so a reader settles it up to now.
// Later charges start there, and no reader sees the time run backwards.
void SchedulerState::settle_user_locked(ProcessControlBlock& process, const ThreadControlBlock* selected, u64 now)
{
    constexpr u64 certain_ns = 100'000'000;
    for (auto& thread : process.live_threads())
    {
        if ((selected && &thread != selected) || !thread.user_since_ns || now < thread.user_since_ns + certain_ns)
        {
            continue;
        }
        const auto elapsed = now - thread.user_since_ns;
        thread.user_ns += elapsed;
        process.user_ns_ += elapsed;
        thread.user_since_ns = now;
    }
}

static u64 residency_ns(
    const SchedulerState& scheduler,
    const ProcessControlBlock& process,
    const ThreadControlBlock* selected,
    u64 now,
    bool classified
)
{
    u64 total = selected ? selected->cpu_ns : process.cpu_ns();
    // Exit marks a record before vacate_cpu_slot folds its last slice.
    for (const auto& thread : process.thread_records())
    {
        if ((selected && &thread != selected) || thread.on_cpu >= smp::max_cpus)
        {
            continue;
        }
        const auto since = scheduler.cpu_slot(thread.on_cpu).times.read().since_ns;
        // Neither side of the split can claim an entry until the backend returns.
        const auto end = classified && thread.user_since_ns ? thread.user_since_ns : now;
        if (since && end > since)
        {
            total += end - since;
        }
    }
    return total;
}

SchedulerState::TaskCounts SchedulerState::task_counts()
{
    TaskCounts result{};
    for (auto& slot : slots_)
    {
        if (!slot.visible())
        {
            continue;
        }
        auto process = pin(slot.pid.load(std::memory_order_relaxed));
        if (!process || process.slot() != &slot)
        {
            continue;
        }
        TaskHold hold{slot};
        result.live += process->live_count();
        if (process->execution() != ProcessExecution::kernel_thread && !process->job_control().stopped)
        {
            for (const auto& thread : process->live_threads())
            {
                result.runnable += thread.state == ProcessState::running || thread.state == ProcessState::runnable;
            }
        }
    }
    return result;
}

// A remote reader can be the first observer after a long quiet interval.
// Sample outside the table lock, then commit each five-second period once.
void SchedulerState::sample_load(u64 now, std::optional<u32> runnable)
{
    constexpr u64 interval = 5'000'000'000, scale = 1'000'000;
    const auto period = static_cast<u32>(now / interval);
    if (period <= load_period_.load(std::memory_order_acquire))
    {
        return;
    }
    const auto active = (runnable ? *runnable : task_counts().runnable) * scale;
    const TableHold table{task_table_};
    const auto previous = load_period_.load(std::memory_order_relaxed);
    if (period <= previous)
    {
        return;
    }
    const auto periods = period - previous;
    constexpr std::array<u64, 3> decay{920044, 983471, 994460};
    for (usize i = 0; i < decay.size(); ++i)
    {
        auto factor = scale;
        auto step = decay[i];
        for (auto n = periods; n; n >>= 1)
        {
            if (n & 1)
            {
                factor = factor * step / scale;
            }
            step = step * step / scale;
        }
        auto& value = load_fixed_[i];
        value = (value * factor + active * (scale - factor)) / scale;
        load_average_[i].store(static_cast<u32>((value + 5000) / 10000), std::memory_order_relaxed);
    }
    load_period_.store(period, std::memory_order_release);
}

CpuUsage SchedulerState::thread_usage(const ProcessControlBlock& process, const ThreadControlBlock& thread)
{
    auto& slot = task_slot(process);
    TaskHold hold{slot};
    const auto now = accounting_now();
    settle_user_locked(slot.block(), &thread, now);
    const auto total = residency_ns(*this, process, &thread, now, true);
    return {thread.user_ns, total > thread.user_ns ? total - thread.user_ns : 0};
}

std::optional<u64> SchedulerState::cpu_clock_ns(ProcessId pid, ThreadId tid, bool user_only)
{
    auto target = pin(pid);
    if (!target)
    {
        return {};
    }
    TaskHold hold{*target.slot()};
    if (target->departed())
    {
        return {};
    }
    const ThreadControlBlock* selected = nullptr;
    if (tid)
    {
        for (const auto& thread : target->live_threads())
        {
            if (thread.tid == tid)
            {
                selected = &thread;
                break;
            }
        }
        if (!selected)
        {
            return {};
        }
    }
    const auto now = accounting_now();
    if (!user_only)
    {
        return residency_ns(*this, target.slot()->block(), selected, now, false);
    }
    u64 user = selected ? selected->user_ns : target->user_ns_;
    for (const auto& thread : target->live_threads())
    {
        if ((!selected || &thread == selected) && thread.user_since_ns && now > thread.user_since_ns)
        {
            user += now - thread.user_since_ns;
        }
    }
    return user;
}

CpuUsage SchedulerState::cpu_usage(const ProcessControlBlock& process, i32 who)
{
    TaskHold hold{task_slot(process)};
    if (who == -1)
    {
        return process.children_usage_;
    }
    const auto* selected = who == 1 ? cpu_slots_[smp::current_cpu()].thread : nullptr;
    if (who == 1 && (!selected || selected->owner != process.pid()))
    {
        return {};
    }
    const auto now = accounting_now();
    settle_user_locked(task_slot(process).block(), selected, now);
    const auto total = residency_ns(*this, process, selected, now, true);
    const auto user = selected ? selected->user_ns : process.user_ns_;
    return {user, total > user ? total - user : 0};
}

void SchedulerState::begin_probe(smp::CpuId cpu)
{
    if (cpu >= cpu_slots_.size() || !cpu_slots_[cpu].occupied())
    {
        return;
    }
    auto& current = cpu_slots_[cpu];
    TaskHold hold{task_slot(*current.process)};
    // A probe arriving during the check must survive the next park.
    current.thread->probe = false;
}

bool SchedulerState::resume_current(smp::CpuId cpu)
{
    if (cpu >= smp::max_cpus)
    {
        return false;
    }
    auto& current = cpu_slots_[cpu];
    if (!current.occupied() || !current.process || !current.thread || current.thread->tid != current.tid)
    {
        return false;
    }
    TaskHold hold{task_slot(*current.process)};
    if (current.thread->state == ProcessState::runnable)
    {
        current.thread->state = ProcessState::running;
    }
    return current.thread->state == ProcessState::running;
}

void SchedulerState::settle_park(smp::CpuId cpu, WaitClass wait_class, bool probe)
{
    smp::require_outside_reader(smp::RcuCheck::transition, __func__);
    if (cpu >= smp::max_cpus)
    {
        return;
    }
    auto& current = cpu_slots_[cpu];
    if (!current.occupied() || !current.process || !current.thread || current.thread->tid != current.tid
        || !in_table(*current.process))
    {
        return;
    }
    auto& thread = *current.thread;
    TaskHold hold{task_slot(*current.process)};
    if (thread.state != ProcessState::blocked || !thread.wait_registration.active())
    {
        return;
    }
    if (thread.wait_class == WaitClass::deferred)
    {
        return;
    }
    thread.wait_class = wait_class;
    // The owner check at park: put_prev queues a probed thread.
    if (probe)
    {
        thread.probe = true;
    }
}

ThreadId SchedulerState::live_native_tid(const ProcessControlBlock& process, ThreadId requested)
{
    TaskHold hold{task_slot(process)};
    ThreadId selected{};
    for (const auto& thread : process.live_threads())
    {
        if (thread.native_active && thread.state != ProcessState::exited && (!requested || thread.tid == requested)
            && (!selected || thread.tid < selected))
        {
            selected = thread.tid;
        }
    }
    return selected;
}

SchedulerState::WaitSnapshot SchedulerState::wait_snapshot(
    const ProcessControlBlock& process,
    const ThreadControlBlock& thread
) const
{
    if (!in_table(process))
    {
        return {};
    }
    auto& slot = const_cast<SchedulerState*>(this)->task_slot(process);
    TaskHold hold{slot};
    if (slot.state() != ProcessLifecycle::live || slot.pid.load(std::memory_order_acquire) != process.pid()
        || process.departed() || thread.slot_state != ThreadSlotState::live || thread.owner != process.pid())
    {
        return {};
    }
    const auto& registration = thread.wait_registration;
    const auto view = thread.state != ProcessState::blocked || !registration.active() ? WaitView::not_waiting
                      : thread.on_cpu != no_cpu                                       ? WaitView::armed
                                                                                      : WaitView::parked;
    return {
        thread.state,
        view,
        thread.wait_class,
        registration.ticket(),
        registration.active() ? thread.wait_reason : thread.completed_reason,
        registration.active() ? thread.wait_key : thread.completed_key,
        registration.completion(),
        registration.active(),
        thread.probe || thread.queued_cpu != no_cpu,
        process.job_.continue_generation,
        thread.tid
    };
}

SchedulerState::IdleCheck SchedulerState::enter_idle(smp::CpuId cpu)
{
    if (cpu >= smp::max_cpus)
    {
        return IdleCheck::halt;
    }
    idle_[cpu].store(true, std::memory_order_relaxed);
    if constexpr (smp::concurrent_locks)
    {
        // Idle side of the handshake, a store-buffering pair with
        // notify_cpu: after this fence either a pusher sees the flag and
        // wakes this CPU, or the loads below see its entry.
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    if (run_queues_.get(cpu).size() != 0)
    {
        idle_[cpu].store(false, std::memory_order_relaxed);
        return IdleCheck::own_work;
    }
    if constexpr (smp::concurrent_locks)
    {
        for (smp::CpuId other = 0; other < cpu_count_; ++other)
        {
            if (other != cpu && cpu_online(other) && run_queues_.get(other).size() != 0)
            {
                return IdleCheck::steal_hint;
            }
        }
    }
    return IdleCheck::halt;
}

usize SchedulerState::audit_queues()
{
    usize repairs = 0;
    const TableHold table{task_table_};
    for (auto slot_index : occupied_slots())
    {
        auto& slot = slots_[slot_index];
        if (slot.state() != ProcessLifecycle::live)
        {
            continue;
        }
        u32 placed = 0;
        {
            TaskGuard guard{slot};
            auto& process = slot.block();
            // A frozen group's threads stay unqueued on purpose (spec 4.8).
            if (process.execution() != ProcessExecution::user_process || slot.flagged(RunFlag::frozen)
                || (process.job_.stopped && !slot.flagged(RunFlag::pending_exit)))
            {
                continue;
            }
            for (auto& thread : process.live_threads())
            {
                const auto index = process.slot_of(thread);
                if (index < max_threads_per_process
                    && (slot.queued_cpu[index].load(std::memory_order_relaxed) != thread.queued_cpu
                        || slot.on_cpu[index].load(std::memory_order_relaxed) != thread.on_cpu))
                {
                    smp::count_check(smp::KernelCheck::queue, "placement mirror differs from its TCB");
                }
                if (!thread.native_active || thread.on_cpu != no_cpu || thread.queued_cpu != no_cpu)
                {
                    continue;
                }
                if (thread.state == ProcessState::blocked && !thread.wait_registration.active())
                {
                    // stuck_completed: the wait completed without a wake.
                    smp::count_check(smp::KernelCheck::audit_repairs, "audit: blocked thread with a completed wait");
                    thread.wait_reason = ThreadWaitReason::none;
                    thread.wait_key = 0;
                    thread.state = ProcessState::runnable;
                }
                else if (may_queue(slot, thread))
                {
                    // orphan_runnable: may run, but nothing holds an entry for it.
                    smp::count_check(
                        smp::KernelCheck::audit_repairs,
                        "audit: runnable thread neither queued nor on a CPU"
                    );
                }
                else
                {
                    continue;
                }
                ++repairs;
                if (const auto cpu = enqueue_locked(slot, thread); cpu != no_cpu)
                {
                    placed |= 1u << cpu;
                }
            }
        }
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if ((placed & (1u << cpu)) != 0)
            {
                notify_cpu(cpu);
            }
        }
    }
    return repairs;
}

Status SchedulerState::mark_on_cpu(ProcessId pid, ThreadId tid, smp::CpuId cpu)
{
    smp::check_bkl("SchedulerState::mark_on_cpu");
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (!cpu_online(cpu))
    {
        return Status::invalid_argument("thread CPU is not online");
    }
    auto* process = find(pid);
    auto* thread = find_thread(pid, tid);
    if (!process || !thread)
    {
        return Status::not_found("thread not found");
    }
    if (thread->on_cpu == cpu)
    {
        return Status::success();
    }
    if (thread->on_cpu != no_cpu)
    {
        return Status::busy("thread is running on another CPU");
    }
    if (cpu_slots_[cpu].occupied())
    {
        return Status::busy("CPU already runs another thread");
    }
    if (thread->vfork_child || thread->state != ProcessState::runnable || process->state() == ProcessState::zombie
        || process->state() == ProcessState::exited || process->job_.stopped || !thread_admits(*process, *thread, cpu)
        || (in_table(*process) && task_slot(*process).flagged(RunFlag::frozen)))
    {
        return Status::invalid_argument("thread cannot run on this CPU");
    }
    occupy_cpu(cpu, *process, *thread);
    return Status::success();
}

Status SchedulerState::clear_on_cpu(ProcessId pid, ThreadId tid, smp::CpuId cpu)
{
    smp::check_bkl("SchedulerState::clear_on_cpu");
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("thread CPU is not configured");
    }
    auto* process = find(pid);
    auto* thread = find_thread(pid, tid);
    if (!process || !thread)
    {
        return Status::not_found("thread not found");
    }
    if (thread->on_cpu != cpu)
    {
        return Status::invalid_argument("thread is not on this CPU");
    }
    // put_prev for that CPU: a running thread becomes runnable and is queued.
    vacate_cpu_slot(cpu);
    return Status::success();
}

void SchedulerState::forget_queued(const ProcessControlBlock& process, ThreadControlBlock& thread)
{
    if (!in_table(process))
    {
        if (thread.queued_cpu < smp::max_cpus)
        {
            static_cast<void>(run_queues_.get(thread.queued_cpu).remove(thread.queue_node, handle_of(process, thread)));
        }
        thread.queued_cpu = no_cpu;
        return;
    }
    auto& slot = task_slot(process);
    TaskHold hold{slot};
    forget_queued_locked(slot, thread);
}

void SchedulerState::forget_queued_locked(ProcessSlot& slot, ThreadControlBlock& thread)
{
    if (thread.queued_cpu == no_cpu)
    {
        return;
    }
    if (thread.queued_cpu < smp::max_cpus)
    {
        static_cast<void>(
            run_queues_.get(thread.queued_cpu).remove(thread.queue_node, handle_of(slot.block(), thread))
        );
    }
    set_queued_locked(slot, thread, no_cpu);
}

void SchedulerState::vacate_cpu_slot(usize cpu)
{
    smp::require_outside_reader(smp::RcuCheck::transition, __func__);
    auto& current = cpu_slots_[cpu];
    current.parked = false;
    auto* process = current.process;
    auto* thread = current.thread;
    const auto tid = current.tid;
    current.pid = 0;
    current.tid = 0;
    current.process = nullptr;
    current.thread = nullptr;
    if (!process)
    {
        return;
    }
    if (!in_table(*process))
    {
        auto times = current.times.read();
        times.current = {};
        times.since_ns = 0;
        current.times.write(times);
        if (thread && thread->tid == tid && thread->on_cpu == cpu)
        {
            thread->on_cpu = no_cpu;
        }
        return;
    }
    auto& slot = task_slot(*process);
    smp::CpuId placed = no_cpu;
    {
        TaskHold hold{slot};
        auto times = current.times.read();
        u64 now{}, ran{};
        current.times.publish(
            [&]
            {
                now = accounting_now();
                ran = times.since_ns && now > times.since_ns ? now - times.since_ns : 0;
                times.current = {};
                times.since_ns = 0;
                times.busy_ns += ran;
                return times;
            }
        );
        auto& traffic = block_traffic[cpu];
        slot.block().folded_io_.read_bytes += traffic.reads - traffic.start_reads;
        slot.block().folded_io_.write_bytes += traffic.writes - traffic.start_writes;
        slot.block().folded_io_.cancelled_write_bytes += traffic.cancelled - traffic.start_cancelled;
        slot.block().cpu_ns_ += ran;
        if (thread && thread->tid == tid && thread->on_cpu == cpu)
        {
            if (thread->state == ProcessState::running)
            {
                thread->state = ProcessState::runnable;
            }
            thread->cpu_ns += ran;
            const auto shared = run_queues_.get(cpu).contended_runtime(now, ran, times.busy_ns);
            thread->fair_lag_ns =
                lag_after_run(thread->fair_lag_ns, charged_runtime(shared, thread->nice, thread->sharing));
            placed = enqueue_locked(slot, *thread);
            // Off the queue it sleeps: its lag shrinks until it is queued again.
            if (placed == no_cpu)
            {
                thread->fair_slept_ns = now;
                current.parked = thread->state == ProcessState::blocked && thread->wait_registration.active();
            }
            const bool peer = placed != no_cpu && placed != 0 && thread_admits(*process, *thread, 0);
            // A steal requires both the queue entry and the off-CPU mirror.
            set_on_cpu_locked(slot, *thread, no_cpu);
            if (peer)
            {
                smp::return_work[0].post();
            }
        }
        // The CPU-slot pin taken by occupy; the last one of a reaped slot frees it.
        if (slot.pins == 0)
        {
            smp::count_check(smp::KernelCheck::pin, "CPU slot pin underflow");
        }
        else if (--slot.pins == 0 && slot.state() == ProcessLifecycle::reaped)
        {
            ProcessPin::free_locked(slot);
        }
    }
    notify_cpu(placed);
}

void SchedulerState::name_thread(ProcessControlBlock& process, ThreadControlBlock& thread, std::string_view name)
{
    TaskHold hold{task_slot(process)};
    process.name_thread(thread, name);
}

u64 SchedulerState::process_cpu_ns(const ProcessControlBlock& process)
{
    if (!in_table(process))
    {
        return process.cpu_ns_;
    }
    TaskHold hold{task_slot(process)};
    return residency_ns(*this, process, nullptr, accounting_now(), false);
}

SchedulerState::CpuTime SchedulerState::cpu_time(smp::CpuId cpu) const
{
    if (cpu >= cpu_slots_.size())
    {
        return {};
    }
    return cpu_slots_[cpu].times.observe(
        [&](CpuTimes::Sample times)
        {
            const auto now = accounting_now();
            const auto ran = times.since_ns && now > times.since_ns ? now - times.since_ns : 0;
            const auto busy = times.busy_ns + ran;
            return CpuTime{busy, now > busy ? now - busy : 0};
        }
    );
}

void SchedulerState::occupy_cpu(smp::CpuId cpu, ProcessControlBlock& process, ThreadControlBlock& thread)
{
    // Once secondary CPUs are admitted, a CPU fills only its own slot: a
    // free syscall on another CPU reads its bound caller, never a remote write.
    if constexpr (smp::lock_debug_enabled)
    {
        if (smp::bkl_checks_armed.load(std::memory_order_relaxed) && cpu != smp::current_cpu())
        {
            smp::count_bkl_violation("SchedulerState::occupy_cpu on another CPU");
        }
    }
    auto& current = cpu_slots_[cpu];
    if (current.occupied() && current.thread == &thread && current.tid == thread.tid && thread.on_cpu == cpu)
    {
        // Dispatched again in place: the slot keeps its pin.
        TaskHold hold{task_slot(process)};
        thread.state = ProcessState::running;
        ++thread.dispatch_count;
        ++thread.cpu_time_ticks;
        const bool account_cpu = process_counts_as_cpu_work(process);
        process.record_dispatch(cpu, account_cpu);
        current.times.dispatch(account_cpu);
        return;
    }
    if (current.occupied() || current.process)
    {
        vacate_cpu_slot(cpu);
    }
    if (!in_table(process))
    {
        return;
    }
    auto& slot = task_slot(process);
    TaskHold hold{slot};
    occupy_locked(cpu, slot, thread);
}

void SchedulerState::occupy_locked(smp::CpuId cpu, ProcessSlot& slot, ThreadControlBlock& thread)
{
    auto& process = slot.block();
    auto& current = cpu_slots_[cpu];
    if (current.occupied())
    {
        smp::count_check(smp::KernelCheck::pin, "occupied CPU slot dispatched again");
    }
    forget_queued_locked(slot, thread);
    if (thread.state != ProcessState::blocked)
    {
        thread.state = ProcessState::running;
    }
    ++thread.dispatch_count;
    ++thread.cpu_time_ticks;
    thread.last_cpu = cpu;
    set_on_cpu_locked(slot, thread, cpu);
    const bool account_cpu = process_counts_as_cpu_work(process);
    process.record_dispatch(cpu, account_cpu);
    // The CPU-slot pin (spec 3.2 (b)): the slot outlives a reap until put_prev.
    ++slot.pins;
    current.pid = process.pid();
    current.tid = thread.tid;
    auto& traffic = block_traffic[cpu];
    traffic.start_reads = traffic.reads;
    traffic.start_writes = traffic.writes;
    traffic.start_cancelled = traffic.cancelled;
    current.process = &process;
    current.thread = &thread;
    static_assert(max_task_id <= ~u32{0}); // One word per identity in CpuTimes.
    auto times = current.times.read();
    current.times.publish(
        [&]
        {
            times.since_ns = accounting_now();
            times.current = {current.pid, current.tid};
            ++times.dispatches;
            times.busy_dispatches += account_cpu;
            return times;
        }
    );
}

void SchedulerState::install_thread(
    ProcessControlBlock& process,
    ThreadControlBlock& slot_thread,
    const ThreadControlBlock& created
)
{
    if (!in_table(process))
    {
        process.folded_io_.add(slot_thread.io.read());
        slot_thread = created;
        slot_thread.start_ns = accounting_now();
        process.update_slot(slot_thread);
        return;
    }
    auto& slot = task_slot(process);
    // A reused exited record's channel entries and deadline go first.
    release_wait_links(process, slot_thread);
    // A thread created by a thread of its process (clone) starts with its
    // creator's mask, set before it is queued: it may be picked at once.
    // It also starts where its creator is on the run queue's clock, so that
    // creating threads yields no CPU time.
    u16 mask = cpu_affinity_any;
    i8 nice = 0;
    SharingPolicy sharing{};
    i64 lag = 0;
    if (const auto cpu = smp::current_cpu(); cpu < cpu_count_)
    {
        if (const auto& creator = cpu_slots_[cpu]; creator.occupied() && creator.process == &process && creator.thread)
        {
            mask = thread_affinity(process, *creator.thread);
            lag = creator.thread->fair_lag_ns;
            nice = creator.thread->reset_on_fork && creator.thread->nice < 0 ? 0 : creator.thread->nice;
            sharing = creator.thread->sharing;
        }
    }
    smp::CpuId placed = no_cpu;
    {
        TaskHold hold{slot};
        forget_wait_deadline_locked(process.thread_index(slot_thread));
        // A reused exited record may still name a stale queue entry.
        forget_queued_locked(slot, slot_thread);
        process.folded_io_.add(slot_thread.io.read());
        slot_thread = created;
        slot_thread.start_ns = accounting_now();
        process.update_slot(slot_thread);
        directory_.install(process.thread_index(slot_thread), created.tid);
        published_id_.store(created.tid, std::memory_order_relaxed);
        slot_thread.on_cpu = no_cpu;
        slot_thread.queued_cpu = no_cpu;
        slot_thread.fair_lag_ns = lag;
        slot_thread.nice = nice;
        slot_thread.sharing = sharing;
        set_on_cpu_locked(slot, slot_thread, no_cpu);
        set_queued_locked(slot, slot_thread, no_cpu);
        store_thread_affinity(process, slot_thread, mask);
        if (process.state_ == ProcessState::created)
        {
            process.set_state(ProcessState::runnable);
        }
        placed = enqueue_locked(slot, slot_thread);
    }
    notify_cpu(placed);
}

Status SchedulerState::set_runnable(ProcessId pid)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    auto* process = find(pid);
    if (!process)
    {
        return Status::not_found("process not found");
    }
    if (process->state() == ProcessState::zombie || process->state() == ProcessState::exited)
    {
        return Status::invalid_argument("cannot run an exited process");
    }
    if (process->live_count() == 0)
    {
        return Status::invalid_argument("process has no live thread");
    }
    u32 placed = 0;
    {
        auto& slot = task_slot(*process);
        TaskHold hold{slot};
        // Only the lifecycle is stored: created becomes live.
        process->set_state(ProcessState::runnable);
        for (auto& thread : process->live_threads())
        {
            if (thread.wait_registration.active())
            {
                request_wait_review(review_owners);
            }
            thread.wait_registration.cancel();
            thread.native_deadline.cancel();
            forget_wait_deadline_locked(process->thread_index(thread));
            thread.wait_reason = ThreadWaitReason::none;
            thread.wait_key = 0;
            thread.probe = false;
            thread.state = ProcessState::runnable;
            if (thread.on_cpu == no_cpu)
            {
                if (const auto cpu = enqueue_locked(slot, thread); cpu != no_cpu)
                {
                    placed |= 1u << cpu;
                }
            }
        }
    }
    for (const auto& thread : process->live_threads())
    {
        release_wait_links(*process, thread);
    }
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((placed & (1u << cpu)) != 0)
        {
            notify_cpu(cpu);
        }
    }
    return Status::success();
}

Status SchedulerState::block_process(ProcessId pid)
{
    auto* process = find(pid);
    if (!process)
    {
        return Status::not_found("process not found");
    }
    {
        auto& slot = task_slot(*process);
        TaskHold hold{slot};
        if (group_cpus(pid, 0) & ~(1u << smp::current_cpu()))
        {
            return Status::busy("process is still selected on another CPU");
        }
        for (auto& thread : process->live_threads())
        {
            thread.state = ProcessState::blocked;
            thread.probe = false;
            forget_queued_locked(slot, thread);
        }
    }
    if (own_slot(pid))
    {
        put_prev(smp::current_cpu());
    }
    return Status::success();
}

Result<ThreadId> SchedulerState::pick_next_thread(ProcessControlBlock& process, ThreadId current, smp::CpuId cpu)
{
    if (process.record_count() == 0)
    {
        return Status::not_found("process has no threads");
    }

    // Slot order; the search starts after the current thread's slot.
    const usize count = process.thread_slots();
    usize start = 0;
    for (usize i = 0; i < count; ++i)
    {
        if (process.thread_slot(i).slot_state != ThreadSlotState::free && process.thread_slot(i).tid == current)
        {
            start = (i + 1) % count;
            break;
        }
    }

    for (usize offset = 0; offset < count; ++offset)
    {
        auto& thread = process.thread_slot((start + offset) % count);
        if (thread.slot_state != ThreadSlotState::live || thread.vfork_child || !thread_admits(process, thread, cpu))
        {
            continue;
        }
        if (thread.state == ProcessState::runnable
            || (thread.state == ProcessState::running && thread.tid == current
                && !thread_running_on_other_cpu(thread, cpu)))
        {
            return thread.tid;
        }
    }

    return Status::would_block("process has no runnable thread");
}

Result<ProcessId> SchedulerState::dispatch_selected(smp::CpuId cpu, Result<ProcessId> next, ThreadId requested)
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("scheduler cpu id out of range");
    }
    const auto previous_pid = cpu_slots_[cpu].pid;
    const auto previous_tid = cpu_slots_[cpu].tid;
    if (!next)
    {
        return next.status();
    }
    if (requested)
    {
        const auto* thread = find_thread(next.value(), requested);
        const auto* owner = find(next.value());
        if (!thread || !owner || thread->vfork_child || !thread_admits(*owner, *thread, cpu)
            || thread_running_on_other_cpu(*thread, cpu)
            || (thread->state != ProcessState::runnable
                && !(
                    thread->state == ProcessState::running && requested == previous_tid && next.value() == previous_pid
                )))
        {
            return Status::invalid_argument("requested thread cannot be activated");
        }
    }
    auto* selected = find(next.value());
    if (!selected)
    {
        return Status::not_found("selected process disappeared");
    }
    // The current thread stays running until the choice is made: pick_next_thread
    // admits it after every other runnable thread of its process. Occupying the
    // CPU with another thread puts the current one back (runnable).
    auto selected_thread = requested
                               ? Result<ThreadId>(requested)
                               : pick_next_thread(*selected, selected->pid() == previous_pid ? previous_tid : 0, cpu);
    if (!selected_thread)
    {
        return selected_thread.status();
    }
    auto* thread = find_thread(selected->pid(), selected_thread.value());
    if (!thread)
    {
        return Status::not_found("selected thread disappeared");
    }
    occupy_cpu(cpu, *selected, *thread);
    return selected->pid();
}

ProcessId SchedulerState::current_pid(smp::CpuId cpu) const
{
    if (cpu >= cpu_count_)
    {
        return 0;
    }
    const auto& slot = cpu_slots_[cpu];
    return cpu == smp::current_cpu() ? slot.pid : slot.times.read().current.pid;
}

ThreadId SchedulerState::current_tid(smp::CpuId cpu) const
{
    if (cpu >= cpu_count_)
    {
        return 0;
    }
    const auto& slot = cpu_slots_[cpu];
    return cpu == smp::current_cpu() ? slot.tid : slot.times.read().current.tid;
}

// The caller's own process and thread: the ones this CPU's slot names, valid
// without the kernel lock while they run here (spec 3.2 (b), the CPU-slot pin).
const CpuSlot* SchedulerState::own_slot(ProcessId pid) const
{
    const auto cpu = smp::current_cpu();
    if (!pid || cpu >= cpu_count_)
    {
        return nullptr;
    }
    const auto& slot = cpu_slots_[cpu];
    return slot.occupied() && slot.pid == pid && slot.process && slot.thread && slot.process->pid() == pid ? &slot
                                                                                                           : nullptr;
}

ProcessControlBlock* SchedulerState::find(ProcessId pid)
{
    if (const auto* own = own_slot(pid))
    {
        return own->process;
    }
    check_lookup("SchedulerState::find");
    auto* slot = visible_slot(pid);
    return slot ? &slot->block() : nullptr;
}

const ProcessControlBlock* SchedulerState::find(ProcessId pid) const
{
    if (const auto* own = own_slot(pid))
    {
        return own->process;
    }
    check_lookup("SchedulerState::find");
    const auto* slot = visible_slot(pid);
    return slot ? &slot->block() : nullptr;
}

ProcessSlot* SchedulerState::visible_slot(ProcessId pid)
{
    return const_cast<ProcessSlot*>(static_cast<const SchedulerState*>(this)->visible_slot(pid));
}

const ProcessSlot* SchedulerState::visible_slot(ProcessId pid) const
{
    auto i = slot_of(pid);
    return i && slots_[*i].names(pid) ? &slots_[*i] : nullptr;
}

std::optional<usize> SchedulerState::slot_of(ProcessId pid) const
{
    auto i = directory_.lookup(pid);
    if (!i || *i % max_threads_per_process)
    {
        return {};
    }
    const auto slot = *i / max_threads_per_process;
    if (slots_[slot].pid.load(std::memory_order_acquire) != pid)
    {
        return {};
    }
    return slot;
}

ProcessPin SchedulerState::pin(ProcessId pid)
{
    auto* slot = visible_slot(pid);
    return slot ? ProcessPin::acquire(*slot, pid) : ProcessPin{};
}

ProcessSlot* SchedulerState::claim_process_slot()
{
    const TableHold table{task_table_};
    const auto index = directory_.claim(next_slot_);
    if (!index)
    {
        return nullptr;
    }
    auto& slot = slots_[*index];
    TaskHold hold{slot};
    next_slot_ = (*index + 1) % max_processes;
    slot.directory = &directory_;
    slot.number = static_cast<u16>(*index);
    slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::embryo), std::memory_order_release);
    return &slot;
}

void SchedulerState::release_process_slot(ProcessSlot& slot)
{
    const TableHold table{task_table_};
    release_slot(slot);
}

void SchedulerState::free_thread_slot(ProcessControlBlock& process, ThreadControlBlock& thread)
{
    store_thread_affinity(process, thread, cpu_affinity_any);
    if (!in_table(process))
    {
        forget_queued(process, thread);
        process.folded_io_.add(thread.io.read());
        thread = ThreadControlBlock{};
        process.update_slot(thread);
        return;
    }
    // A free slot keeps no channel entry and no deadline (spec 3.3).
    release_wait_links(process, thread);
    // The placement mirrors follow the reset.
    auto& slot = task_slot(process);
    TaskHold hold{slot};
    // A wake can queue the waiter until this reset takes the task lock.
    forget_queued_locked(slot, thread);
    forget_wait_deadline_locked(process.thread_index(thread));
    directory_.erase(process.thread_index(thread));
    process.folded_io_.add(thread.io.read());
    thread = ThreadControlBlock{};
    process.update_slot(thread);
    set_on_cpu_locked(slot, thread, no_cpu);
    set_queued_locked(slot, thread, no_cpu);
}

u16 SchedulerState::thread_affinity(const ProcessControlBlock& process, const ThreadControlBlock& thread) const
{
    const auto index = process.thread_index(thread);
    if (index >= max_thread_slots || slots_[index / max_threads_per_process].pcb != &process)
    {
        return cpu_affinity_any;
    }
    return static_cast<u16>(
        slots_[index / max_threads_per_process].thread_affinity[index % max_threads_per_process].load(
            std::memory_order_relaxed
        )
    );
}

void SchedulerState::store_thread_affinity(
    const ProcessControlBlock& process,
    const ThreadControlBlock& thread,
    u16 mask
)
{
    const auto index = process.thread_index(thread);
    if (index >= max_thread_slots || slots_[index / max_threads_per_process].pcb != &process)
    {
        return;
    }
    auto& slot = slots_[index / max_threads_per_process];
    slot.thread_affinity[index % max_threads_per_process].store(mask, std::memory_order_relaxed);
    // The process mask's mirror follows too: exec sets the PCB mask directly.
    slot.affinity.store(process.cpu_affinity_mask(), std::memory_order_release);
    post_group_work(process);
}

ThreadControlBlock* SchedulerState::thread_at(ThreadHandle handle)
{
    smp::check_bkl("SchedulerState::thread_at");
    if (!handle.valid() || handle.index >= max_thread_slots)
    {
        return nullptr;
    }
    auto& slot = slots_[handle.index / max_threads_per_process];
    const auto state = slot.state();
    if (!lifecycle_visible(state))
    {
        return nullptr;
    }
    auto* const thread = slot.block().stored_slot(handle.index % max_threads_per_process);
    return thread && state != ProcessLifecycle::free && state != ProcessLifecycle::embryo
                   && thread->slot_state != ThreadSlotState::free && thread->tid == handle.tid
               ? thread
               : nullptr;
}

const ThreadControlBlock* SchedulerState::thread_at(ThreadHandle handle) const
{
    return const_cast<SchedulerState*>(this)->thread_at(handle);
}

bool SchedulerState::queued_on(smp::CpuId cpu, ThreadRef ref) const
{
    const auto* process = find(ref.pid);
    if (!process || cpu >= smp::max_cpus)
    {
        return false;
    }
    for (const auto& thread : process->thread_records())
    {
        if (thread.tid == ref.tid)
        {
            return run_queues_.get(cpu).contains(handle_of(*process, thread));
        }
    }
    return false;
}

usize SchedulerState::background_process_count() const
{
    usize count = 0;
    for (const auto& process : process_range())
    {
        if (process.background())
        {
            ++count;
        }
    }
    return count;
}

CpuSchedulingStats SchedulerState::cpu_stats(smp::CpuId cpu) const
{
    if (cpu >= cpu_count_)
    {
        return {};
    }
    const auto& slot = cpu_slots_[cpu];
    const auto times = slot.times.read();
    return {times.dispatches, times.busy_dispatches, times.current.pid, times.current.tid};
}

u64 SchedulerState::total_dispatches() const
{
    u64 total = 0;
    for (usize i = 0; i < cpu_count_; ++i)
    {
        total += cpu_slots_[i].times.read().dispatches;
    }
    return total;
}

u64 SchedulerState::total_accounted_dispatches() const
{
    u64 total = 0;
    for (usize i = 0; i < cpu_count_; ++i)
    {
        total += cpu_slots_[i].times.read().busy_dispatches;
    }
    return total;
}

u8 SchedulerState::cpu_usage_percent(smp::CpuId cpu) const
{
    if (cpu >= cpu_count_)
    {
        return 0;
    }
    const auto times = cpu_slots_[cpu].times.read();
    return times.dispatches ? static_cast<u8>((times.busy_dispatches * 100u) / times.dispatches) : 0;
}

u8 SchedulerState::process_usage_percent(ProcessId pid) const
{
    const auto total = total_dispatches();
    if (total == 0)
    {
        return 0;
    }
    const auto* process = find(pid);
    if (process == nullptr)
    {
        return 0;
    }
    return static_cast<u8>((process->accounted_cpu_time_ticks() * 100u) / total);
}

u16 SchedulerState::configured_cpu_mask() const
{
    if (cpu_count_ >= smp::max_cpus)
    {
        return cpu_affinity_any;
    }
    return static_cast<u16>((1u << cpu_count_) - 1u);
}

namespace
{
constexpr usize field_start = (sizeof(ProcessControlBlock) + 63) & ~usize{63};
constexpr usize thread_bank_pages = (thread_bank_slots * sizeof(ThreadControlBlock) + 4095) / 4096;
} // namespace

Status SchedulerState::bind_process_frames(memory::FrameAllocator& frames, usize limit, usize reserve)
{
    if (created_processes_)
    {
        return Status::busy("process storage already in use");
    }
    auto status = process_runs_.bind(frames, limit, reserve);
    frame_backed_ = status.ok();
    return status;
}

uptr SchedulerState::allocate_run(usize pages)
{
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
    // Standalone hosted schedulers have no boot memory map.
    if (!frame_backed_)
    {
        return reinterpret_cast<uptr>(std::aligned_alloc(4096, pages * 4096));
    }
#endif
    auto run = process_runs_.allocate_object_run(pages, 4096, false);
    return run ? run.value() : 0;
}

void SchedulerState::release_run(uptr base, usize pages)
{
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
    if (!frame_backed_)
    {
        std::free(reinterpret_cast<void*>(base));
        return;
    }
#endif
    if (!process_runs_.release_object_run(base, pages))
    {
        smp::count_check(smp::KernelCheck::pin, "process page release failed");
    }
}

ThreadControlBlock* SchedulerState::grow_threads(ProcessControlBlock& process)
{
    for (auto*& bank : process.banks_)
    {
        if (bank)
        {
            continue;
        }
        const auto base = allocate_run(thread_bank_pages);
        if (!base)
        {
            return nullptr;
        }
        auto* slots = reinterpret_cast<ThreadControlBlock*>(base);
        for (usize i = 0; i < thread_bank_slots; ++i)
        {
            ::new (static_cast<void*>(slots + i)) ThreadControlBlock{};
        }
        bank = slots;
        return slots;
    }
    return nullptr;
}

Status SchedulerState::allocate_block(ProcessSlot& slot, ProcessId pid, std::string_view name)
{
    const auto pages = (field_start + fields_.bytes() + 4095) / 4096;
    const uptr base = allocate_run(pages);
    if (!base)
    {
        return Status::no_memory("process storage exhausted");
    }
    slot.pcb = ::new (reinterpret_cast<void*>(base)) ProcessControlBlock(pid, name);
    slot.pcb->charges_ = &process_charges_;
    process_charges_.acquire(slot.pcb->credentials().uid);
    slot.storage = this;
    slot.retire = [](void* owner, u16 index, ProcessControlBlock* block)
    { static_cast<SchedulerState*>(owner)->release_block(index, block); };
    if (prepare_fields_)
    {
        const smp::ScopedSpinLock guard(fields_lock_);
        if (auto status = prepare_fields_(base + field_start, field_count_ + 1); !status)
        {
            return status;
        }
        ++field_count_;
        fields_.set(slot.number, base + field_start);
    }
    return {};
}

void SchedulerState::release_block(u16 index, ProcessControlBlock* block)
{
    if (prepare_fields_)
    {
        const smp::ScopedSpinLock guard(fields_lock_);
        if (fields_.get(index))
        {
            fields_.set(index, 0);
            --field_count_;
        }
    }
    process_charges_.release(block->credentials().uid);
    static_assert(std::is_trivially_destructible_v<ThreadControlBlock>);
    for (auto* bank : block->banks_)
    {
        if (bank)
        {
            release_run(reinterpret_cast<uptr>(bank), thread_bank_pages);
        }
    }
    block->~ProcessControlBlock();
    release_run(reinterpret_cast<uptr>(block), (field_start + fields_.bytes() + 4095) / 4096);
}
#if __STDC_HOSTED__ && !defined(OK_KERNEL_FREESTANDING)
SchedulerState::~SchedulerState()
{
    // Hosted fixtures can discard a scheduler with live files.
    descriptions_.visit(
        [](const OpenFileDescription& file)
        {
            if (file.alias)
            {
                const fs::notify::Lock::Guard hold(fs::notify::lock);
                auto& slot = fs::notify::aliases[file.slot_id];
                if (slot.alias.load() == file.alias)
                {
                    slot.alias.store(nullptr);
                }
            }
            if (file.desktop.kind == DesktopKind::mqueue)
            {
                mqueue::close(file.desktop);
            }
            if (file.desktop.kind == DesktopKind::inotify)
            {
                fs::notify::release(file.desktop);
            }
        }
    );
    mqueue::drain(this);
    for (auto* ring : pipe_rings_)
    {
        if (ring)
        {
            release_run(reinterpret_cast<uptr>(ring), 1);
        }
    }
    for (auto& slot : slots_)
    {
        if (slot.visible())
        {
            for (const auto& thread : slot.block().thread_records())
            {
                release_wait_links(slot.block(), thread);
            }
        }
        slot.reclaim();
    }
}
#endif

SchedulerState::SchedulerState()
{
    descriptions_.publish(0, OpenFileDescription{.used = true, .readable = true, .input_console = true});
    descriptions_.publish(1, OpenFileDescription{.used = true, .writable = true, .console = true, .flags = 1u});
    descriptions_.publish(2, OpenFileDescription{.used = true, .writable = true, .console = true, .flags = 1u});
    description_use_.peak = 3;
    initialize_resources(boot_resources_);
    reset_console_terminal();
}

void SchedulerState::initialize_resources(ProcessResources& resources)
{
    resources = {};
    for (i32 fd = 0; fd < 3; ++fd)
    {
        static_cast<void>(install_descriptor(resources, fd, static_cast<u16>(fd)));
    }
}

OpenFileDescription* SchedulerState::open_description(u16 id)
{
    return descriptions_.get(id);
}

const OpenFileDescription* SchedulerState::open_description(u16 id) const
{
    return descriptions_.get(id);
}

DescriptionPositionLock* SchedulerState::position_lock(const OpenFileDescription* description)
{
    return descriptions_.position(description);
}

ProcessId SchedulerState::resources_owner(const ProcessResources& resources) const
{
    for (const auto& process : process_range())
    {
        if (&process.resources() == &resources)
        {
            return process.pid();
        }
    }
    return 0;
}

Status SchedulerState::set_native_udp_service(net::NativeUdpService& service)
{
    if (native_udp_service_ == &service)
    {
        return Status::success();
    }
    {
        const OfdTableLock::Guard table(ofd_table_);
        bool owned{};
        descriptions_.visit([&](const auto& open) { owned |= static_cast<bool>(open.native_udp_handle); });
        if (owned)
        {
            return Status::busy("open descriptions still own the service");
        }
    }
    native_udp_service_ = &service;
    return Status::success();
}

Status SchedulerState::set_native_tcp_service(net::NativeTcpStreamService& service)
{
    if (native_tcp_service_ == &service)
    {
        return {};
    }
    {
        const OfdTableLock::Guard table(ofd_table_);
        bool owned{};
        descriptions_.visit([&](const auto& open) { owned |= static_cast<bool>(open.native_tcp_handle); });
        if (owned)
        {
            return Status::busy("open descriptions still own the service");
        }
    }
    if (native_tcp_service_ && native_tcp_service_->active_streams())
    {
        return Status::busy("TCP service reservations still own stream resources");
    }
    if (native_tcp_service_)
    {
        const auto protocol = native_tcp_service_->endpoints().pools();
        if (protocol.connections || protocol.listeners || protocol.prepared)
        {
            return Status::busy("TCP service protocol retirement has not drained");
        }
    }
    if (auto status = service.endpoints().status(); !status)
    {
        return status;
    }
    native_tcp_service_ = &service;
    return {};
}

Status SchedulerState::set_shared_memory_files(user::native::SharedMemoryFiles& service)
{
    if (shared_memory_files_ == &service)
    {
        return {};
    }
    if (!service.ready())
    {
        return Status::not_initialized("shared memory file service is unavailable");
    }
    {
        const OfdTableLock::Guard table(ofd_table_);
        bool owned{};
        descriptions_.visit([&](const auto& open) { owned |= static_cast<bool>(open.native_shared_file); });
        if (owned)
        {
            return Status::busy("open descriptions still own the service");
        }
    }
    if (shared_memory_files_)
    {
        const auto ledger = shared_memory_files_->ledger();
        if (ledger.files || ledger.retained_frames || ledger.reserved_cells)
        {
            return Status::busy("shared memory aliases or retirement still own their file service");
        }
    }
    shared_memory_files_ = &service;
    return {};
}

Status SchedulerState::drain_all_resources()
{
    // Refuse before consuming any other process or boot descriptor. A prepared
    // operation owns a PID-resolved reservation until publication/cancellation.
    {
        const OfdTableLock::Guard table(ofd_table_);
        if (active_unix_receives_ || active_descriptor_reservations_)
        {
            return Status::busy("prepared descriptor operations prevent global resource drain");
        }
    }
    if (resource_drain_report_.active)
    {
        return Status::busy("scheduler resource cleanup is already active");
    }
    resource_drain_report_.active = true;
    ResourceDrainAdmission admission{resource_drain_report_.active};
    count_resource_event(resource_drain_report_.operations);
    auto consumed = consume_resources(boot_resources_);
    if (!consumed && resource_drain_report_.first_failure)
    {
        record_resource_failure(consumed, -1, invalid_description, 0, false);
    }
    for (auto& process : process_range())
    {
        consumed = consume_resources(process.resources());
        if (!consumed && resource_drain_report_.first_failure)
        {
            record_resource_failure(consumed, -1, invalid_description, 0, false);
        }
    }
    resource_drain_report_.descriptions_remaining = 0;
    resource_drain_report_.reservations_remaining = 0;
    {
        const OfdTableLock::Guard table(ofd_table_);
        descriptions_.visit(
            [&](const auto& open)
            {
                if (open.references)
                {
                    ++resource_drain_report_.descriptions_remaining;
                }
                else if (open.slot_id >= 3)
                {
                    ++resource_drain_report_.reservations_remaining;
                }
            }
        );
    }
    if (!resource_drain_report_.first_failure)
    {
        return resource_drain_report_.first_failure;
    }
    if (resource_drain_report_.descriptions_remaining || resource_drain_report_.reservations_remaining)
    {
        return Status::busy("open descriptions still own external pins or reservations");
    }
    mqueue::drain(this);
    return {};
}

usize SchedulerState::open_description_count() const
{
    usize count = 0;
    const OfdTableLock::Guard table(ofd_table_);
    descriptions_.visit([&](const auto& open) { count += open.references != 0; });
    return count;
}

Status SchedulerState::activate(ProcessId pid, smp::CpuId cpu)
{
    if (cpu >= cpu_count_)
    {
        return Status::invalid_argument("invalid activation CPU");
    }
    if (pid == 0)
    {
        put_prev(cpu);
        return Status::success();
    }
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    if (process->state() == ProcessState::blocked || process->state() == ProcessState::zombie
        || process->state() == ProcessState::exited || !process->can_run_on(cpu))
    {
        return Status::invalid_argument("process cannot be activated");
    }
    if (process->state() == ProcessState::created)
    {
        static_cast<void>(set_runnable(pid));
    }
    auto selected = dispatch_selected(cpu, pid);
    return selected ? Status::success() : selected.status();
}

Status SchedulerState::activate_thread(ProcessId pid, ThreadId tid, smp::CpuId cpu)
{
    auto* process = find(pid);
    if (!tid || cpu >= cpu_count_ || !process
        || (process->state() != ProcessState::runnable && process->state() != ProcessState::running)
        || !process->can_run_on(cpu) || process->job_.stopped)
    {
        return Status::invalid_argument("thread owner cannot be activated");
    }
    if (const auto* thread = find_thread(pid, tid); thread && !thread_admits(*process, *thread, cpu))
    {
        return Status::invalid_argument("thread affinity excludes this CPU");
    }
    auto selected = dispatch_selected(cpu, pid, tid);
    return selected ? Status::success() : selected.status();
}

Result<i32> SchedulerState::create_job(ProcessId pid, bool kill_on_close)
{
    auto* creator = find(pid);
    if (!creator || creator->execution() != ProcessExecution::user_process || creator->process_job_
        || !user::is_system_uid(creator->credential_word(ProcessControlBlock::CredentialWord::euid)))
    {
        return Status::denied("job creation requires a system account outside a job");
    }
    auto slot = prepare_descriptor(pid);
    if (!slot)
    {
        return slot.status();
    }
    JobId id{};
    {
        const TableHold table{task_table_};
        auto result = process_jobs_.create(pid, kill_on_close);
        if (!result)
        {
            return result.status();
        }
        id = result.value();
    }
    return slot.value().publish_checked({.process_job = id}, true);
}

Status SchedulerState::signal_job(ProcessId pid, i32 fd, u32 signal)
{
    auto* owner = find(pid);
    auto pin = owner ? pin_descriptor(owner->resources(), fd, true) : PinnedDescription{};
    if (!pin || !pin->process_job)
    {
        return Status::bad_descriptor("not a job control descriptor");
    }
    {
        const TableHold table{task_table_};
        if (auto status = process_jobs_.signal(pid, pin->process_job, signal, owner->credentials().uid); !status)
        {
            return status;
        }
    }
    notify_cpu(0);
    return {};
}

Result<JobStatus> SchedulerState::job_status(ProcessId pid, i32 fd)
{
    auto* owner = find(pid);
    auto pin = owner ? pin_descriptor(owner->resources(), fd, true) : PinnedDescription{};
    if (!pin || !pin->process_job)
    {
        return Status::bad_descriptor("not a job control descriptor");
    }
    return job_status(*pin.get());
}

JobStatus SchedulerState::job_status(const OpenFileDescription& pinned) const
{
    return job_status(pinned.process_job);
}

JobStatus SchedulerState::job_status(JobId job) const
{
    const TableHold table{task_table_};
    return process_jobs_.status(job);
}

void SchedulerState::close_job_control(JobId id)
{
    {
        const TableHold table{task_table_};
        process_jobs_.close(id);
    }
    if (job_work_pending())
    {
        notify_cpu(0);
    }
}

void SchedulerState::release_job_control(JobId id)
{
    const TableHold table{task_table_};
    process_jobs_.unbind(id);
}

void SchedulerState::leave_process_job(ProcessControlBlock& process)
{
    OwedWakeBatch owed{owed_wakes_};
    const auto id = process.process_job_;
    {
        const TableHold table{task_table_};
        process.process_job_ = 0;
        if (!process_jobs_.depart(id, process.process_slot()))
        {
            return;
        }
        owed.owe(static_cast<u8>(ThreadWaitReason::job_empty), id);
    }
    wake_waiters(ThreadWaitReason::job_empty, id);
}

std::optional<SchedulerState::JobDelivery> SchedulerState::take_job_signal()
{
    const TableHold table{task_table_};
    if (const auto delivery = process_jobs_.take())
    {
        return JobDelivery{
            slots_[delivery->slot].block().pid(),
            delivery->signal,
            delivery->sender_pid,
            delivery->sender_uid
        };
    }
    return {};
}

Status SchedulerState::inherit_descriptors(ProcessResources& parent, FileDescriptorTable& child)
{
    for (;;)
    {
        i32 missing;
        {
            const FilesLock::Lock::Guard files(parent.files_lock.lock());
            if (parent.unix_receive_operations || parent.prepared_descriptor_operations)
            {
                return Status::busy("prepared descriptor operation cannot be cloned by fork");
            }
            missing = child.missing_leaf(parent.files);
            if (missing < 0)
            {
                // Parent references keep every rollback local to this hold.
                const OfdTableLock::Guard table(ofd_table_);
                Status result{};
                for (auto fd = parent.files.next_open(0); fd >= 0; fd = parent.files.next_open(fd + 1))
                {
                    const auto& slot = *parent.files.entry(fd);
                    auto* open = open_description(slot.description);
                    if (!open || open != slot.open || !open->references)
                    {
                        result = Status::bad_descriptor("fork found a stale open description");
                        break;
                    }
                    if (open->process_local())
                    {
                        continue; // The child gets no copy and no reference.
                    }
                    if (open->references == ~usize{0})
                    {
                        result = Status::overflow("fork open description references would overflow");
                        break;
                    }
                    ++open->references;
                    child.assign(fd, slot);
                }
                if (!result)
                {
                    child.visit([](i32, const FileDescriptor& slot) { --slot.open->references; });
                }
                return result;
            }
        }
        if (auto status = child.ensure(missing, pipe_pages_); !status)
        {
            return status;
        }
    }
}

// Task creation and credential changes are serialized by the kernel lock.
// A zombie leader counts until wait, a reaped record held by a pin does not.
bool SchedulerState::exceeds_nproc(const ProcessControlBlock& process, bool creating) const
{
    const auto uid = process.credentials().uid;
    const auto limit = process.resources().limits.tasks.current;
    if (!uid || limit == ~u64{0})
    {
        return false;
    }
    usize total = creating ? 1 : 0;
    for (const auto& member : processes())
    {
        if (member.credentials().uid == uid)
        {
            const auto live = member.live_count();
            total += live ? live : 1;
        }
    }
    for (auto index : staged_forks_.indices())
    {
        total += slots_[index].block().credentials().uid == uid;
    }
    return total > limit;
}

Result<ProcessId> SchedulerState::fork_process(ProcessId parent, bool publish)
{
    return build_fork(parent, publish, false);
}

Result<ProcessId> SchedulerState::stage_vfork(ProcessId parent)
{
    return build_fork(parent, false, true);
}

Result<ProcessId> SchedulerState::build_fork(ProcessId parent, bool publish, bool borrow)
{
    smp::check_bkl("SchedulerState::fork_process");
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    auto* source = find(parent);
    if (source == nullptr)
    {
        return Status::not_found("parent process not found");
    }
    if (source->resources().unix_receive_operations || source->resources().prepared_descriptor_operations)
    {
        return Status::busy("prepared descriptor operation cannot be cloned by fork");
    }
    if (source->departed() || source->record_count() == 0)
    {
        return Status::invalid_argument("parent process is not alive");
    }
    if (source->live_count() == 0)
    {
        return Status::invalid_argument("cannot fork a retired thread group");
    }
    // Fork capacity is a retryable process-resource limit (EAGAIN), not an
    // arithmetic overflow. Check before retaining cwd or descriptor ownership.
    if (!process_charges_.admits(source->credentials().uid) || exceeds_nproc(*source, true))
    {
        return Status::would_block("real UID process limit reached");
    }
    if (source->children().full() || directory_.full())
    {
        return Status::would_block("fork process or child table capacity exceeded");
    }
    if (next_task_id_ > max_task_id)
    {
        return Status::overflow("process or thread identity exhausted");
    }
    const ThreadControlBlock* calling_thread = &source->leader();
    for (const auto& thread : source->thread_records())
    {
        if (thread.tid == current_tid(smp::current_cpu()) && current_pid() == parent)
        {
            calling_thread = &thread;
        }
    }
    if (source->resources().cwd_node)
    {
        if (auto status = source->resources().cwd_node->retain(); !status.ok())
        {
            return status;
        }
    }
    auto slot = prepare_process(next_task_id_, source->name(), calling_thread->context, &source->resources());
    if (!slot)
    {
        if (source->resources().cwd_node)
        {
            static_cast<void>(source->resources().cwd_node->release());
        }
        return slot.status();
    }
    ++next_task_id_;
    auto* child = &slot.value()->block();
    child->name_thread(child->leader(), source->thread_name(*calling_thread));
    child->executable_ = source->executable_;
    child->command_line_ = source->command_line_;
    child->command_line_size_ = source->command_line_size_;
    // Native runtime materializes distinct mappings and tables before it makes
    // the child runnable. Copy only the scalar and retained scheduler resources.
    const auto& parent_resources = source->resources();
    auto& child_resources = child->resources();
    child_resources.personality = parent_resources.personality;
    child_resources.oom.adjustment = parent_resources.oom.adjustment;
    child_resources.oom.floor = parent_resources.oom.floor;
    child_resources.mappings = parent_resources.vm().mappings;
    child_resources.cwd_node = parent_resources.cwd_node;
    child_resources.cwd_path = parent_resources.cwd_path;
    child_resources.cwd_mount_id = parent_resources.cwd_mount_id;
    child_resources.program_break_base = parent_resources.vm().program_break_base;
    child_resources.program_break = parent_resources.vm().program_break;
    child_resources.program_break_limit = parent_resources.vm().program_break_limit;
    child_resources.next_mapping_address = parent_resources.vm().next_mapping_address;
    child_resources.file_mode_mask = parent_resources.file_mode_mask;
    child_resources.event_queues_disabled = __atomic_load_n(&parent_resources.event_queues_disabled, __ATOMIC_RELAXED);
    child_resources.limits = parent_resources.limits;
    child->has_execed_ = false;
    child->console_epoch_ = console_input_.inherit(source->console_epoch_);
    child->ctty_detached_ = source->ctty_detached_;
    child->set_credentials(source->credentials());
    child->dumpable_ = source->dumpable_;
    child->set_groups(source->groups());
    child->set_execution(source->execution());
    child->set_address_space_id(next_address_space_id_++);
    child->set_background(source->background());
    child->set_priority(source->priority());
    child->set_cpu_affinity_mask(source->cpu_affinity_mask());
    task_slot(*child).affinity.store(source->cpu_affinity_mask(), std::memory_order_release);
    auto& child_thread = child->leader();
    child_thread.no_new_privs = calling_thread->no_new_privs;
    child_thread.priority = calling_thread->priority;
    child_thread.nice = calling_thread->reset_on_fork && calling_thread->nice < 0 ? 0 : calling_thread->nice;
    child_thread.sharing = calling_thread->sharing;
    child_thread.reset_on_fork = false;
    // Forking yields no CPU time either (install_thread).
    child_thread.fair_lag_ns = calling_thread->fair_lag_ns;
    child_thread.tls = calling_thread->tls;
    child_thread.native_signal_mask = calling_thread->native_signal_mask;
    store_thread_affinity(*child, child_thread, thread_affinity(*source, *calling_thread));
    child_thread.native_frame = calling_thread->native_frame;
    child_thread.native_active = false;
    child_thread.syscall_pending = false;
    child_thread.native_deadline = {};
    child_thread.tls.clear_tid_address = 0;
    child_thread.tls.set_tid_address = 0;
    child_thread.tls.robust_list = 0;
    child_thread.tls.robust_list_length = 0;
    child_thread.wait_reason = ThreadWaitReason::none;
    child->set_parent(parent, calling_thread->tid);
    staged_forks_.set(child->process_slot(), true);
    const auto id = child->pid();
    // The embryo now reserves both identity and UID quota. Its rows are
    // private until publication, even while another group is forking.
    const auto copied = [&]() -> Status
    {
        const smp::ProcessWork work{
            smp::ProcessPhase::copy,
            !borrow && current_pid() == parent && !source->resources().vfork_memory && single_threaded(*source)
                && (parent_resources.memory.area_count() || parent_resources.files.open_count() > 3)
        };
        if (!borrow)
        {
            const AddressSpaceGate::Hold hold(source->resources().vm().mm);
            if (auto status = child_resources.memory.clone_from(parent_resources.vm().memory); !status)
            {
                return status;
            }
        }
        return inherit_descriptors(source->resources(), child_resources.files);
    }();
    if (!copied)
    {
        child_resources.files.clear(); // Inheritance rolled back the references.
        if (auto status = discard_fork(parent, id); !status)
        {
            return status;
        }
        return copied;
    }
    if (publish)
    {
        if (auto status = publish_fork(parent, id); !status)
        {
            if (auto discarded = discard_fork(parent, id); !discarded)
            {
                return discarded;
            }
            return status;
        }
    }
    return id;
}

ProcessControlBlock* SchedulerState::staged_fork(ProcessId parent, ProcessId child)
{
    smp::check_bkl("SchedulerState::staged_fork");
    for (auto index : staged_forks_.indices())
    {
        auto& slot = slots_[index];
        if (slot.state() == ProcessLifecycle::embryo && slot.block().pid() == child
            && slot.block().parent_pid() == parent)
        {
            return &slot.block();
        }
    }
    return nullptr;
}

Status SchedulerState::discard_fork(ProcessId parent, ProcessId child)
{
    auto* process = staged_fork(parent, child);
    if (!process)
    {
        return Status::not_found("fork embryo not found");
    }
    if (process->leader().entry_stack.pool || process->leader().kernel_stack_top
        || process->resources().native_space.root || !process->resources().native_pages.empty())
    {
        return Status::busy("fork still owns native resources");
    }
    staged_forks_.set(process->process_slot(), false);
    release_resources(process->resources());
    release_process_slot(task_slot(*process));
    return {};
}

Status SchedulerState::publish_fork(ProcessId parent, ProcessId child, const PinnedDescription* control)
{
    auto* process = staged_fork(parent, child);
    if (!process)
    {
        return Status::not_found("fork embryo not found");
    }
    smp::CpuId placed = no_cpu;
    {
        // A group kill either sees the child or condemns the parent first.
        const TableHold table{task_table_};
        auto* source = visible_slot(parent);
        if (!source || source->block().departed())
        {
            return Status::not_found("fork parent departed");
        }
        if (shutdown_admission_closed_)
        {
            return Status::denied("scheduler shutdown admission is closed");
        }
        {
            TaskGuard guard{*source};
            if (source->flagged(RunFlag::pending_exit) || source->transition == GroupTransition::exit)
            {
                return Status::interrupted("fork parent has a pending exit");
            }
            const auto& resources = process->resources();
            if (source->flagged(RunFlag::frozen) && !resources.vfork_memory)
            {
                return Status::interrupted("fork parent is frozen");
            }
            if (resources.vfork_claimer && !resources.vfork_memory)
            {
                // Arm before publication. A failed publication rolls back through release_vfork.
                auto* caller = find_thread(parent, resources.vfork_claimer);
                if (!caller || caller->vfork_child)
                {
                    return Status::fault("missing vfork caller");
                }
                forget_queued_locked(*source, *caller);
                caller->vfork_child = static_cast<u32>(child);
            }
        }
        const auto inherited = source->block().process_job_;
        const JobId selected = control && *control ? (*control)->process_job : 0;
        if (control && !selected)
        {
            return Status::bad_descriptor("job fork requires a control descriptor");
        }
        if (inherited || selected)
        {
            if (auto status = process_jobs_.admit(parent, inherited, selected); !status)
            {
                return status;
            }
        }
        if (auto status = source->block().append_child(child); !status)
        {
            return status;
        }
        if (inherited || selected)
        {
            process->process_job_ = selected ? selected : inherited;
            process_jobs_.attach(process->process_job_, process->process_slot());
        }
        process->group_ = source->block().group_;
        process->session_ = source->block().session_;
        process->set_state(ProcessState::runnable);
        process->leader().state = ProcessState::runnable;
        staged_forks_.set(process->process_slot(), false);
        auto& slot = task_slot(*process);
        source->block().resources().nproc_exceeded = false;
        publish_slot(slot, child);
        published_id_.store(child, std::memory_order_relaxed);
        ++created_processes_;
        TaskGuard guard{slot};
        placed = enqueue_locked(slot, process->leader());
    }
    notify_cpu(placed);
    return {};
}

// Linux getters accept a live nonleader TID as well as a PID. Completed
// nonleaders are no longer addressable, while a leader remains until reap.
const ProcessControlBlock* SchedulerState::session_process(ProcessId task) const
{
    if (const auto* process = find(task))
    {
        return process;
    }
    auto* thread = const_cast<SchedulerState*>(this)->find_thread_by_tid(task);
    return thread ? find(thread->owner) : nullptr;
}

Result<ProcessId> SchedulerState::process_group(ProcessId caller, i32 pid) const
{
    if (!find(caller))
    {
        return Status::no_process("calling process not found");
    }
    if (pid < 0)
    {
        return Status::no_process("process identity is negative");
    }
    const auto* process = session_process(pid == 0 ? caller : static_cast<ProcessId>(pid));
    if (!process)
    {
        return Status::no_process("process group target not found");
    }
    return process->process_group_id();
}

Result<ProcessId> SchedulerState::session_id(ProcessId caller, i32 pid) const
{
    if (!find(caller))
    {
        return Status::no_process("calling process not found");
    }
    if (pid < 0)
    {
        return Status::no_process("process identity is negative");
    }
    const auto* process = session_process(pid == 0 ? caller : static_cast<ProcessId>(pid));
    if (!process)
    {
        return Status::no_process("session target not found");
    }
    return process->session_id();
}

// Under the task table, a move can remove the last match or bring a report.
void SchedulerState::change_process_group(ProcessControlBlock& process, ProcessId group)
{
    const auto previous = process.process_group_id();
    if (previous == group)
    {
        return;
    }
    process.group_.id = group;
    const auto parent = process.parent_pid();
    if (!parent)
    {
        return;
    }
    bool pending;
    {
        TaskHold hold{task_slot(process)};
        pending = process.departed() || process.job_.stop_report || process.job_.continue_report;
    }
    wake_waiters(ThreadWaitReason::child, child_channel(parent, child_group_wait_key(previous)));
    if (pending)
    {
        wake_waiters(ThreadWaitReason::child, child_channel(parent, child_group_wait_key(group)));
    }
}

Status SchedulerState::set_process_group(ProcessId caller, i32 pid, i32 pgid)
{
    const auto* source = find(caller);
    if (!source)
    {
        return Status::no_process("calling process not found");
    }
    if (pid == 0)
    {
        pid = static_cast<i32>(caller);
    }
    if (pgid == 0)
    {
        pgid = pid;
    }
    // Match Linux ordering: a negative defaulted PGID precedes PID lookup.
    if (pgid < 0)
    {
        return Status::invalid_argument("process group identity is negative");
    }
    if (pid < 0)
    {
        return Status::no_process("process identity is negative");
    }
    auto* process = find(static_cast<ProcessId>(pid));
    if (!process)
    {
        return session_process(static_cast<ProcessId>(pid))
                   ? Status::invalid_argument("only a thread group leader may change process groups")
                   : Status::no_process("process group target not found");
    }
    if (process->pid() != caller)
    {
        if (process->parent_pid() != caller)
        {
            return Status::no_process("process is not a child of the caller");
        }
        if (process->session_id() != source->session_id())
        {
            return Status::permission("child is outside the calling session");
        }
        if (process->has_execed_)
        {
            return Status::denied("child has already replaced its image");
        }
    }
    if (process->session_id() == process->pid())
    {
        return Status::permission("a session leader cannot change process groups");
    }
    if (pgid != pid)
    {
        bool same_session_group = false;
        for (const auto& member : process_range())
        {
            if (member.process_group_id() == static_cast<ProcessId>(pgid)
                && member.session_id() == source->session_id())
            {
                same_session_group = true;
            }
        }
        if (!same_session_group)
        {
            return Status::permission("process group does not exist in the calling session");
        }
    }
    {
        PtyDeparture departure;
        std::optional<TableHold> table{std::in_place, task_table_};
        if (process->process_group_id() != static_cast<ProcessId>(pgid))
        {
            departure.prepare(*this, *process, table, task_table_);
        }
        change_process_group(*process, static_cast<ProcessId>(pgid));
    }
    {
        // A lost console authority's wake, owed until cancel_console_epoch
        // woke the channel (spec 4.10).
        OwedWakeBatch owed{owed_wakes_};
        owed.owe(static_cast<u8>(ThreadWaitReason::console_read), process->console_epoch_);
        if (console_input_.inherit(process->console_epoch_))
        {
            cancel_console_epoch(process->console_epoch_);
        }
    }
    return Status::success();
}

Result<ProcessId> SchedulerState::create_session(ProcessId caller)
{
    auto* process = find(caller);
    if (!process)
    {
        return Status::no_process("calling process not found");
    }
    if (process->session_id() == caller)
    {
        return Status::permission("calling process is already a session leader");
    }
    // Membership, rather than the lifetime of the original group leader,
    // reserves an identity. Retained zombies remain members until reap.
    for (const auto& member : process_range())
    {
        if (member.process_group_id() == caller)
        {
            return Status::permission("calling process identity already names a process group");
        }
    }
    {
        PtyDeparture departure;
        std::optional<TableHold> table{std::in_place, task_table_};
        departure.prepare(*this, *process, table, task_table_);
        process->session_.id = caller;
        change_process_group(*process, caller);
    }
    process->ctty_detached_ = false;
    {
        OwedWakeBatch owed{owed_wakes_};
        owed.owe(static_cast<u8>(ThreadWaitReason::console_read), process->console_epoch_);
        if (console_input_.inherit(process->console_epoch_))
        {
            cancel_console_epoch(process->console_epoch_);
        }
    }
    return caller;
}

Status SchedulerState::preflight_replace_image(ProcessId pid, const arch::CpuContext& context) const
{
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (auto status = arch::validate_architecture(context.architecture); !status.ok())
    {
        return status;
    }
    const auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    if (process->resources().unix_receive_operations || process->resources().prepared_descriptor_operations)
    {
        return Status::busy("prepared UNIX receive must finish before exec");
    }
    if (process->departed())
    {
        return Status::invalid_argument("cannot exec an exited process");
    }
    if (group_cpus(pid, 0) & ~(1u << smp::current_cpu()))
    {
        return Status::busy("cannot exec while another CPU runs the process");
    }
    if (process->record_count() == 0)
    {
        return Status::invalid_argument("process has no thread");
    }
    if (process->live_count() == 0)
    {
        return Status::invalid_argument("cannot exec a retired thread group");
    }
    return Status::success();
}

Status SchedulerState::replace_image(ProcessId pid, arch::CpuContext context, const MemoryMap& memory)
{
    smp::check_bkl("SchedulerState::replace_image");
    if (auto status = preflight_replace_image(pid, context); !status)
    {
        return status;
    }
    auto* process = find(pid);
    for (const auto& thread : process->thread_records())
    {
        if (thread.entry_stack.pool || thread.kernel_stack_top)
        {
            return Status::busy("entry stack references must be escrowed before exec");
        }
    }
    // The last refusal: a copy, as `memory` may be the process's own.
    MemoryMap next;
    if (auto status = next.clone_from(memory); !status)
    {
        return status;
    }
    if (native_tcp_service_)
    {
        const net::ServiceScope net;
        native_tcp_service_->cancel_process(pid);
    }
    process->retire_identity();
    // The native exec claimer closes these after retiring the old VM's futex words.
    if (transition(pid) != GroupTransition::exec)
    {
        static_cast<void>(close_on_exec_descriptors(process->resources()));
    }
    process->memory_map() = std::move(next);
    // Ordinary successful exec retains effective IDs and refreshes saved IDs.
    // Executable set-ID bits and secure-exec are not enabled by this transition.
    auto credentials = process->credentials();
    credentials.suid = credentials.euid;
    credentials.sgid = credentials.egid;
    process->set_credentials(credentials);
    process->resources().mappings = {};
    process->resources().program_break = process->resources().program_break_base;
    process->resources().next_mapping_address = 0x2000'0000;
    process->signals() = {};
    const auto cpu = smp::current_cpu();
    const bool on_this_cpu = cpu < cpu_count_ && cpu_slots_[cpu].occupied() && cpu_slots_[cpu].pid == pid
                             && cpu_slots_[cpu].process == process;
    auto& thread = process->leader();
    if (on_this_cpu && in_table(*process) && cpu_slots_[cpu].thread != &thread)
    {
        auto& slot = task_slot(*process);
        TaskHold hold{slot};
        auto& current = cpu_slots_[cpu];
        auto& caller = *current.thread;
        // Move the running slice with its owner before freeing the worker.
        thread.no_new_privs = caller.no_new_privs;
        thread.parent_death_signal = caller.parent_death_signal;
        thread.cpu_ns = caller.cpu_ns;
        thread.user_ns = caller.user_ns;
        thread.user_since_ns = caller.user_since_ns;
        forget_queued_locked(slot, thread);
        set_on_cpu_locked(slot, caller, no_cpu);
        set_on_cpu_locked(slot, thread, cpu);
        current.tid = thread.tid;
        current.thread = &thread;
        auto times = current.times.read();
        times.current.tid = thread.tid;
        current.times.write(times);
    }
    // Siblings hold nothing any more (their leases are escrowed): their
    // slots are cleared in place and the leader's slot carries the image.
    for (usize index = 1; index < process->thread_slots(); ++index)
    {
        if (process->thread_slot(index).slot_state != ThreadSlotState::free)
        {
            free_thread_slot(*process, process->thread_slot(index));
        }
    }
    thread.context = context;
    thread.tls = {};
    // A shared socket can still have the old image's ticket queued. The hold below
    // takes the queue entry, the reset and the new placement together.
    const auto reset_wait = [&]
    {
        thread.native_deadline.cancel();
        thread.wait_registration.cancel();
        request_wait_review(review_owners);
        thread.console_wait_epoch = 0;
        thread.vfork_child = 0;
        thread.wait_reason = ThreadWaitReason::none;
        thread.wait_key = 0;
        thread.probe = false;
        thread.state = ProcessState::runnable;
        thread.slot_state = ThreadSlotState::live;
        process->update_slot(thread);
    };
    process->set_execution(
        context.mode == arch::PrivilegeMode::user ? ProcessExecution::user_process : ProcessExecution::kernel_thread
    );
    process->set_address_space_id(next_address_space_id_++);
    process->has_execed_ = true;
    __atomic_store_n(&process->dumpable_, true, __ATOMIC_RELEASE);
    // The old image cannot resume. Exec reuses the native_space storage.
    if (audio::lifecycle.exit)
    {
        audio::lifecycle.exit(static_cast<u32>(pid));
    }
    // The exec runs on the caller's CPU, whose slot names the process: the
    // leader takes that slot (a sibling caller's record was freed above) and
    // stays on this CPU until the step's put_prev queues it. Picks run
    // without the kernel lock (WP6), so a leader queued here could start on
    // another CPU while this exec still finishes with its records. A leader
    // that was parked or had exited is queued only when no CPU of this
    // process runs the exec (a kernel claimer).
    smp::CpuId placed = no_cpu;
    if (in_table(*process))
    {
        release_wait_links(*process, thread);
        auto& slot = task_slot(*process);
        TaskHold hold{slot};
        reset_wait();
        forget_wait_deadline_locked(process->thread_index(thread));
        // The exec claim ends with its commit: no sibling is left to thaw.
        if (slot.transition == GroupTransition::exec)
        {
            slot.transition = GroupTransition::none;
            slot.transition_tid = 0;
            slot.set_flag(RunFlag::frozen, false);
        }
        if (thread.on_cpu == no_cpu)
        {
            placed = enqueue_locked(slot, thread);
        }
    }
    else
    {
        reset_wait();
    }
    notify_cpu(placed);
    return Status::success();
}

Status SchedulerState::exit_process(ProcessId pid, i32 code)
{
    return finish_process(pid, code, 0);
}

Status SchedulerState::terminate_process(ProcessId pid, u8 signal)
{
    // The common mechanism retains all 128 signals used by MIPS Linux ABIs.
    // The existing raw wait word remains lossy for signal 128.
    if (signal == 0 || signal > 128)
    {
        return Status::invalid_argument("invalid termination signal");
    }
    return finish_process(pid, 0, signal);
}

Status SchedulerState::finish_process(ProcessId pid, i32 code, u8 signal)
{
    smp::check_bkl("SchedulerState::finish_process");
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    if (process->resources().unix_receive_operations || process->resources().prepared_descriptor_operations)
    {
        return Status::busy("prepared descriptor operation must finish before exit");
    }
    if (process->departed())
    {
        return Status::already_exists("process has already exited");
    }
    for (const auto& thread : process->thread_records())
    {
        if (thread.entry_stack.pool || thread.kernel_stack_top)
        {
            return Status::busy("thread entry stacks must be retired before process exit");
        }
    }
    // Adoption is validated before the completion becomes observable.
    if (auto status = begin_process_exit(pid); !status)
    {
        return status;
    }
    process->retire_identity();
    // The terminal hangup is queued before the lease retires (its signals are
    // drained before the orphan pass of the exit commit, as in Linux do_exit).
    hangup_exiting_leader(*process);
    retire_console_process(pid);
    if (native_tcp_service_)
    {
        const net::ServiceScope net;
        native_tcp_service_->cancel_process(pid);
    }
    process->set_exit_code(code);
    process->set_termination_signal(signal);
    if (auto* slot = visible_slot(pid))
    {
        PtyDeparture departure;
        std::optional<TaskHold> hold{std::in_place, *slot};
        departure.prepare(*this, *process, hold, *slot);
        process->set_state(ProcessState::zombie);
        process->job_ = {};
        slot->set_flag(RunFlag::stopped, false);
        for (auto& thread : process->thread_records())
        {
            thread.native_deadline.cancel();
            thread.wait_registration.cancel();
            forget_wait_deadline_locked(process->thread_index(thread));
            thread.syscall_pending = false;
            thread.wait_reason = ThreadWaitReason::none;
            thread.wait_key = 0;
            thread.probe = false;
            thread.state = ProcessState::exited;
            thread.slot_state = ThreadSlotState::exited;
            process->update_slot(thread);
            forget_queued_locked(*slot, thread);
        }
        slot->lifecycle.store(static_cast<u32>(ProcessLifecycle::zombie), std::memory_order_release);
        request_wait_review(review_owners);
    }
    if (process->process_job_)
    {
        leave_process_job(*process);
    }
    track_orphan(*process);
    // A zombie keeps no channel entry and no timer deadline.
    for (const auto& thread : process->thread_records())
    {
        release_wait_links(*process, thread);
    }
    if (const auto index = process->process_slot(); index < max_processes)
    {
        set_process_deadline(index, DeadlineHeap<deadline_keys>::never);
    }
    release_resources(process->resources());
    if (own_slot(pid))
    {
        put_prev(smp::current_cpu());
    }
    wake_job_waiters(*process);
    return Status::success();
}

Status SchedulerState::begin_process_exit(ProcessId pid)
{
    auto* source = find(pid);
    if (!source)
    {
        return Status::not_found("departing process not found");
    }
    auto* init = find(user_adoption_target(pid));
    usize adopted = 0;
    std::array<u32, max_processes / 32> seen{};
    auto first = [&](const ProcessControlBlock& child)
    {
        const auto index = child.process_slot();
        auto& word = seen[index / 32];
        const u32 bit = 1u << (index % 32);
        if (word & bit)
        {
            return false;
        }
        word |= bit;
        return true;
    };
    if (init && !source->children().empty())
    {
        for (auto existing : init->children())
        {
            if (auto* child = find(existing))
            {
                static_cast<void>(first(*child));
            }
        }
    }
    for (auto id : source->children())
    {
        const auto* child = find(id);
        if (!child || child->parent_pid() != pid || !first(*child))
        {
            return Status::fault("invalid or duplicate departing child link");
        }
        adopted += init && child->execution() == ProcessExecution::user_process;
    }
    if (init && init->children().size() + adopted > max_process_children)
    {
        return Status::overflow("init child table full");
    }
    const TableHold table{task_table_};
    {
        // Administrative exit has no native claim. Exclude a pick after the placement check.
        auto& slot = task_slot(*source);
        TaskGuard guard{slot};
        if (group_cpus(pid, 0) & ~(1u << smp::current_cpu()))
        {
            return Status::busy("process is still selected on another CPU");
        }
        slot.set_flag(RunFlag::frozen, true);
    }
    for (const auto child_pid : source->children())
    {
        auto* child = find(child_pid);
        const bool to_init = init && child->execution() == ProcessExecution::user_process;
        child->set_parent(to_init ? user_init_pid : 0);
        track_orphan(*child);
        if (to_init)
        {
            static_cast<void>(init->append_child(child_pid));
            if (child->departed() || child->job_.stop_report || child->job_.continue_report)
            {
                wake_job_waiters(*child);
            }
        }
    }
    source->children().clear();
    return Status::success();
}

ProcessId SchedulerState::user_adoption_target(ProcessId departing) const
{
    const auto* source = find(departing);
    const auto* init = find(user_init_pid);
    if (!source || departing == user_init_pid || source->execution() != ProcessExecution::user_process || !init
        || init->execution() != ProcessExecution::user_process || source->created() || init->created()
        || init->departed())
    {
        return 0;
    }
    return user_init_pid;
}

Result<i32> SchedulerState::wait_process(ProcessId parent, ProcessId child)
{
    auto* parent_process = find(parent);
    auto* process = find(child);
    if (parent_process == nullptr || process == nullptr || process->parent_pid() != parent)
    {
        return Status::not_found("wait child not found");
    }
    if (!process->departed())
    {
        if (current_pid() == parent)
        {
            static_cast<void>(block_current(ThreadWaitReason::child, child));
        }
        return Status::would_block("child has not exited");
    }
    const auto code = process->exit_code();
    auto usage = cpu_usage(*process, 0);
    usage += cpu_usage(*process, -1);
    IoTotals io;
    {
        TaskHold hold{task_slot(*process)};
        io = process->io_totals();
    }
    if (auto status = reap_process(child); !status.ok())
    {
        return status;
    }
    {
        TaskHold hold{task_slot(*parent_process)};
        parent_process->children_usage_ += usage;
        parent_process->folded_io_.add(io);
    }
    return code;
}

Status SchedulerState::reparent_children(ProcessId from, ProcessId to)
{
    if (from == to)
    {
        return Status::invalid_argument("cannot reparent to the same process");
    }
    const TableHold table{task_table_};
    auto* target = find(to);
    auto* source = find(from);
    if (source == nullptr || (to != 0 && target == nullptr))
    {
        return Status::not_found("reparent process not found");
    }
    if (target && target->departed())
    {
        return Status::invalid_argument("reparent destination has exited");
    }
    // Reject descendants before waking any waiter or moving the first child.
    usize depth = 0;
    for (const auto* ancestor = target; ancestor; ancestor = find(ancestor->parent_pid()))
    {
        if (ancestor == source || ++depth > max_processes)
        {
            return Status::invalid_argument("reparent would cycle the process tree");
        }
    }
    if (target != nullptr && target->children().size() + source->children().size() > max_process_children)
    {
        return Status::overflow("reparent child table full");
    }
    for (const auto child : source->children())
    {
        auto* process = find(child);
        if (process == nullptr)
        {
            continue;
        }
        // The old parent's selectors may no longer match any child.
        wake_job_waiters(*process);
        process->set_parent(to);
        track_orphan(*process);
        if (target != nullptr)
        {
            static_cast<void>(target->add_child(child));
            if (process->departed() || process->job_.stop_report || process->job_.continue_report)
            {
                wake_job_waiters(*process);
            }
        }
    }
    source->children().clear();
    return Status::success();
}

Status SchedulerState::reap_process(ProcessId pid)
{
    smp::check_bkl("SchedulerState::reap_process");
    // A dead init is a terminal boot condition; PID 1 is never recycled.
    if (pid == user_init_pid && find(pid))
    {
        return Status::busy("init must remain available for recovery diagnosis");
    }
    auto* process = find(pid);
    if (process == nullptr)
    {
        return Status::not_found("process not found");
    }
    if (!process->departed())
    {
        return Status::invalid_argument("process is not a zombie");
    }
    if (!group_quiesced(pid, 0))
    {
        return Status::busy("process is still selected on a CPU");
    }
    for (const auto& thread : process->thread_records())
    {
        if (thread.entry_stack.pool || thread.kernel_stack_top)
        {
            return Status::busy("thread entry stacks must be retired before reaping");
        }
    }
    if (process->resources().native_space.root != 0 || !process->resources().native_pages.empty())
    {
        return Status::busy("native address space must be released before reaping");
    }
    // Nothing moves: other processes' PCBs, a free syscall's bound caller
    // and pinned slots stay where they are.
    retire_console_process(pid);
#if defined(OK_NATIVE_SIGNAL_RUNTIME)
    if (auto status = user::native::private_signal_before_process_reap(*this); !status)
    {
        return status;
    }
#endif
    const auto parent = process->parent_pid();
    static_cast<void>(reparent_children(pid, 0));
    release_resources(process->resources());
    for (auto& thread : process->thread_records())
    {
        forget_queued(*process, thread);
    }
    auto* slot = visible_slot(pid);
    if (!slot)
    {
        return Status::not_found("process not found");
    }
    // The process released its external resources. Its slot is freed now,
    // or by the last unpin; the PCB stays in place until reallocation.
    const TableHold table{task_table_};
    if (auto* owner = find(parent))
    {
        static_cast<void>(owner->remove_child(pid));
    }
    ReapBatch::retain(*slot, pid);
    orphans_.set(slot->number, false);
    release_slot(*slot);
    return Status::success();
}

Status SchedulerState::detach_completed_child_to_reaper(ProcessId parent, ProcessId child)
{
    if (!parent || !child || parent == child)
    {
        return Status::invalid_argument("completed child requires distinct nonzero identities");
    }
    auto* owner = find(parent);
    auto* process = find(child);
    if (!owner || !process)
    {
        return Status::not_found("completed child relationship not found");
    }
    if (owner->departed())
    {
        return Status::invalid_argument("completed child parent has exited");
    }
    if (process->parent_pid() != parent)
    {
        return Status::invalid_argument("completed child parent does not match");
    }
    usize links = 0;
    for (const auto id : owner->children())
    {
        links += id == child;
    }
    if (links != 1)
    {
        return Status::fault("completed child requires exactly one parent link");
    }
    for (const auto& other : process_range())
    {
        if (other.pid() != parent)
        {
            for (const auto id : other.children())
            {
                if (id == child)
                {
                    return Status::fault("completed child is linked to another parent");
                }
            }
        }
    }
    if (!process->departed())
    {
        return Status::invalid_argument("child completion has not been published");
    }
    if (!process->children().empty())
    {
        return Status::busy("completed child descendants must be reparented first");
    }
    {
        TaskHold hold{task_slot(*process)};
        for (const auto& thread : process->thread_records())
        {
            if (thread.state != ProcessState::exited || thread.entry_stack.pool || thread.kernel_stack_top
                || thread.native_active || thread.syscall_pending || thread.native_deadline.armed()
                || thread.wait_registration.active() || thread.wait_reason != ThreadWaitReason::none || thread.wait_key)
            {
                return Status::busy("completed child threads must be retired first");
            }
        }
    }
    if (!group_quiesced(child, 0))
    {
        return Status::busy("completed child is still selected on a CPU");
    }
    const auto& resources = process->resources();
    if (resources.native_space.root || !resources.native_pages.empty() || resources.files.open_count()
        || resources.memory.area_count() || resources.cwd_node)
    {
        return Status::busy("completed child resources must be released first");
    }
    for (const auto& mapping : resources.mappings)
    {
        if (mapping.used)
        {
            return Status::busy("completed child mappings must be released first");
        }
    }
    // Every rejection above is read-only. Erasing one scalar child-list entry
    // cannot relocate either canonical process or thread storage.
    const TableHold table{task_table_};
    if (auto status = owner->remove_child(child); !status)
    {
        return status;
    }
    process->set_parent(0);
    track_orphan(*process);
    return Status::success();
}

Status SchedulerState::reap_orphans_checked(OrphanReapProgress& progress)
{
    progress = {};
    for (auto slot_index : orphans_.indices())
    {
        ++progress.examined;
        auto& slot = slots_[slot_index];
        if (!slot.visible())
        {
            continue;
        }
        const auto& process = slot.block();
        if (process.pid() == user_init_pid || process.parent_pid() != 0 || !process.departed())
        {
            continue;
        }
        const auto pid = process.pid();
        if (auto status = reap_process(pid); !status)
        {
            progress.failed_pid = pid;
            progress.failed_after_erase = find(pid) == nullptr;
            progress.reaped += progress.failed_after_erase;
            return status;
        }
        ++progress.reaped;
    }
    return Status::success();
}

usize SchedulerState::reap_orphans()
{
    usize reaped = 0;
    for (auto slot_index : orphans_.indices())
    {
        auto& slot = slots_[slot_index];
        if (!slot.visible())
        {
            continue;
        }
        const auto& process = slot.block();
        if (process.pid() != user_init_pid && process.parent_pid() == 0 && process.departed()
            && reap_process(process.pid()).ok())
        {
            ++reaped;
        }
    }
    return reaped;
}

Status SchedulerState::block_current(ThreadWaitReason reason, u64 key)
{
    auto registration = register_current_wait(reason, key);
    return registration ? Status::success() : registration.status();
}

ThreadControlBlock* SchedulerState::find_thread(ProcessId pid, ThreadId tid)
{
    // The caller's own thread; its siblings are looked up under the kernel lock.
    if (const auto* own = own_slot(pid); own && own->tid == tid && own->thread->tid == tid)
    {
        return own->thread;
    }
    auto* thread = find_record(tid);
    return thread && thread->owner == pid ? thread : nullptr;
}

ThreadControlBlock* SchedulerState::current_thread()
{
    const auto cpu = smp::current_cpu();
    return find_thread(current_pid(cpu), current_tid(cpu));
}

// The boot CPU can go straight from parking a poll or queue reader to
// the idle handshake. A completion before put_prev still ends the turn.
static bool readiness_park(ThreadWaitReason reason, u64 key)
{
    return reason == ThreadWaitReason::poll
           || (reason == ThreadWaitReason::device_read && (key >> 48) == (epoll_wait_key({}) >> 48));
}

Result<WaitTicket> SchedulerState::register_current_wait(ThreadWaitReason reason, u64 key, WaitClass initial)
{
    if (!smp::rcu_check(smp::RcuCheck::block, __func__))
    {
        return Status::denied("a reader cannot arm a scheduler wait");
    }
    // The CPU's own thread arms under its task lock; no kernel lock is needed.
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission is closed");
    }
    if (reason == ThreadWaitReason::none)
    {
        return Status::invalid_argument("wait requires a reason");
    }
    // The caller is the thread this CPU runs (its CPU slot names it).
    const auto cpu = smp::current_cpu();
    if (cpu >= smp::max_cpus)
    {
        return Status::not_found("no current process to block");
    }
    auto& running = cpu_slots_[cpu];
    auto* process = running.process;
    if (!running.occupied() || process == nullptr || process->pid() != running.pid || !in_table(*process))
    {
        return Status::not_found("no current process to block");
    }
    auto* current = running.thread;
    if (current == nullptr || current->tid != running.tid || current->owner != process->pid())
    {
        return Status::not_found("no current thread to block");
    }
    // Only the owner unlinks. A refused second arm must leave a live
    // ticket's channels intact. Most owners settled their links at pick.
    if (current->wait_links.count)
    {
        {
            TaskHold hold{task_slot(*process)};
            if (current->state != ProcessState::running || current->wait_registration.active())
            {
                return Status::busy("wait owner is not running or already waiting");
            }
        }
        release_wait_links(*process, *current);
    }
    WaitTicket armed{};
    {
        TaskHold hold{task_slot(*process)};
        if (current->state != ProcessState::running || current->wait_registration.active())
        {
            return Status::busy("wait owner is not running or already waiting");
        }
        const bool replacing_cancelled = current->wait_registration.completion() == WaitCompletion::cancelled;
        auto ticket = current->wait_registration.arm(process->pid(), current->tid, process->thread_index(*current));
        if (!ticket)
        {
            return ticket.status();
        }
        armed = ticket.value();
        // The previous runtime owner can still hold pins until the ticket changes.
        if (replacing_cancelled)
        {
            request_wait_review(review_owners);
        }
        current->state = ProcessState::blocked;
        current->wait_reason = reason;
        current->wait_key = key;
        current->probe = false;
        current->wait_class = initial;
        if (cpu || !readiness_park(reason, key))
        {
            smp::return_work[cpu].post();
        }
    }
    // Spec 4.3 A1: linked on its channel after the arm, before the caller
    // releases the lock of the condition it checked.
    if (channel_reason(reason))
    {
        if (!link_wait(armed, reason, key))
        {
            cancel_current_wait(armed);
            return Status::overflow("wait channel sequence exhausted");
        }
    }
    return armed;
}

WaitLinkPage* SchedulerState::grow_links(WaitLinks& links)
{
    if (links.pages && links.pages->used < links.pages->entries.size())
    {
        return links.pages;
    }
    const uptr base = allocate_run(1);
    if (!base)
    {
        return nullptr;
    }
    links.pages = ::new (reinterpret_cast<void*>(base)) WaitLinkPage{links.pages};
    return links.pages;
}

void SchedulerState::release_link_pages(WaitLinkPage* pages)
{
    while (pages)
    {
        auto* page = pages;
        pages = page->next;
        for (usize i = 0; i < page->used; ++i)
        {
            wait_channels_.unlink(page->entries[i]);
        }
        release_run(reinterpret_cast<uptr>(page), 1);
    }
}

bool SchedulerState::link_wait(WaitTicket ticket, ThreadWaitReason reason, u64 key)
{
    if (ticket.index >= max_thread_slots)
    {
        return false;
    }
    if (reason == ThreadWaitReason::child)
    {
        key = child_channel(ticket.owner, key);
    }
    if (!live_wait_owner(slots_[ticket.index / max_threads_per_process], ticket.owner))
    {
        return false;
    }
    auto& thread = indexed_thread(ticket.index);
    auto& links = thread.wait_links;
    const WaitHashTicket identity{
        static_cast<u32>(ticket.thread),
        static_cast<u32>(ticket.generation),
        ticket.index,
        static_cast<u32>(ticket.owner)
    };
    const auto channel = static_cast<u8>(reason);
    u16 entry = WaitChannels::none;
    WaitHashEntry* local = nullptr;
    if (links.count < thread.channels.size())
    {
        local = &thread.channels[links.count];
    }
    else if (links.count < ~u32{0})
    {
        entry = wait_channels_.insert(channel, key, identity, links.head);
        if (entry == WaitChannels::none)
        {
            if (auto* page = grow_links(links))
            {
                local = &page->entries[page->used];
            }
        }
    }
    if (entry != WaitChannels::none || (local && wait_channels_.link(*local, channel, key, identity)))
    {
        auto& slot = slots_[ticket.index / max_threads_per_process];
        {
            TaskHold hold{slot};
            if (pending_wait_locked(slot, ticket))
            {
                if (entry != WaitChannels::none)
                {
                    links.head = entry;
                }
                else if (links.count >= thread.channels.size())
                {
                    ++links.pages->used;
                }
                ++links.count;
                return true;
            }
        }
        // A wake won during publication.
        if (local)
        {
            wait_channels_.unlink(*local);
        }
        else
        {
            static_cast<void>(wait_channels_.release(entry));
        }
        return true;
    }
    if (!wait_pending(ticket))
    {
        return true;
    }
    unqueued_waits_.store(unqueued_waits_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    const auto cpu = smp::current_cpu();
    if (cpu < smp::max_cpus)
    {
        smp::detail::owner_add(smp::evidence_cpus[cpu].unqueued);
    }
    return false;
}

bool SchedulerState::watch_channel(WaitTicket ticket, ThreadWaitReason reason, u64 key)
{
    // The caller's own wait (its CPU slot, below), linked under wait_hash and
    // task like an arm's (WP7a: a free poll watches without the kernel lock).
    if (ticket.index >= max_thread_slots)
    {
        return false;
    }
    const auto cpu = smp::current_cpu();
    if (cpu >= smp::max_cpus || cpu_slots_[cpu].thread == nullptr || cpu_slots_[cpu].tid != ticket.thread)
    {
        return false;
    }
    return link_wait(ticket, reason, key);
}

void SchedulerState::release_wait_links(u32 index)
{
    if (index >= max_thread_slots)
    {
        return;
    }
    auto& links = indexed_thread(index).wait_links;
    WaitLinks taken{};
    {
        auto& slot = slots_[index / max_threads_per_process];
        TaskHold hold{slot};
        taken = links;
        links = {};
    }
    // Each entry is detached if no waker took it, then freed.
    auto& local = indexed_thread(index).channels;
    for (usize i = 0; i < taken.count && i < local.size(); ++i)
    {
        wait_channels_.unlink(local[i]);
    }
    release_link_pages(taken.pages);
    u16 next = taken.head;
    for (usize i = 0; i < taken.count && next != WaitChannels::none; ++i)
    {
        const u16 entry = next;
        static_cast<void>(wait_channels_.release(entry, next));
    }
}

void SchedulerState::wake_linked(WaitHashTicket item, WakeSource source, u32& kicks)
{
    if (item.index >= max_thread_slots)
    {
        return;
    }
    auto& slot = slots_[item.index / max_threads_per_process];
    TaskHold hold{slot};
    if (!live_wait_owner(slot, item.owner))
    {
        return;
    }
    const auto& tcb = slot.block().thread_slot(item.index % max_threads_per_process);
    const auto ticket = tcb.wait_registration.ticket();
    if (ticket.index == item.index && ticket.thread == item.thread && ticket.owner == item.owner
        && static_cast<u32>(ticket.generation) == item.generation)
    {
        // claim_wait borrows this task hold. No notification under it.
        static_cast<void>(complete_wait(ticket, WaitCompletion::ready, source, kicks));
    }
}

void SchedulerState::release_wait_links(const ProcessControlBlock& process, const ThreadControlBlock& thread)
{
    if (in_table(process))
    {
        release_wait_links(process.thread_index(thread));
    }
}

void SchedulerState::settle_wait_links(smp::CpuId cpu)
{
    if (cpu >= smp::max_cpus)
    {
        return;
    }
    const auto& current = cpu_slots_[cpu];
    if (!current.occupied() || !current.process || !current.thread || !in_table(*current.process))
    {
        return;
    }
    const auto index = current.process->thread_index(*current.thread);
    if (index >= max_thread_slots || indexed_thread(index).wait_links.count == 0)
    {
        return;
    }
    {
        TaskHold hold{task_slot(*current.process)};
        if (current.thread->wait_registration.active())
        {
            return;
        }
    }
    release_wait_links(index);
}

void SchedulerState::publish_earliest_locked()
{
    const auto next = first_deadline();
    const auto previous = earliest_.load(std::memory_order_relaxed);
    if (next == previous)
    {
        return;
    }
    smp::count_shared_writes(1);
    earliest_.store(next, std::memory_order_release);
    if (next < previous)
    {
        smp::return_work[0].post_before_wake();
    }
}

void SchedulerState::forget_wait_deadline_locked(u32 index)
{
    if (index >= deadline_thread_keys)
    {
        return;
    }
    auto& thread = indexed_thread(index);
    if (!thread.deadline_armed)
    {
        return;
    }
    thread.deadline_armed = false;
    const DeadlineLock::Guard guard{deadline_lock_};
    if (deadlines_.remove(thread.wait_deadline))
    {
        publish_earliest_locked();
    }
}

namespace
{
void wake_timer_owner(bool earlier)
{
    if (earlier && idle_window.earlier(smp::current_cpu() != 0))
    {
        smp::send_ipi(0, smp::ipi_kick);
    }
}
} // namespace

bool SchedulerState::arm_wait_deadline(WaitTicket ticket, u64 deadline, DeadlineAction action)
{
    if (ticket.index >= deadline_thread_keys)
    {
        return false;
    }
    bool earlier;
    {
        auto& slot = slots_[ticket.index / max_threads_per_process];
        TaskHold hold{slot};
        const auto* owner = pending_wait_locked(slot, ticket);
        if (!owner)
        {
            return false;
        }
        const DeadlineLock::Guard guard{deadline_lock_};
        auto& node = indexed_thread(ticket.index).wait_deadline;
        const auto& entry = node.value;
        // One wait, one deadline: the earlier of two arms of the same wait.
        const DeadlineEntry armed{
            ticket.index,
            static_cast<u32>(ticket.owner),
            static_cast<u32>(ticket.thread),
            ticket.generation,
            action
        };
        if (node.height && entry.owner == armed.owner && entry.thread == armed.thread
            && entry.generation == armed.generation && node.key <= deadline)
        {
            return true;
        }

        earlier = deadline < first_deadline();
        deadlines_.set(node, armed, deadline);
        indexed_thread(ticket.index).deadline_armed = true;
        if (earlier && smp::current_cpu() == 0 && owner->on_cpu == 0
            && readiness_park(owner->wait_reason, owner->wait_key) && !idle_window.valid())
        {
            // The timer owner itself is parking. It samples the published
            // head before halt. An open idle window still needs a post.
            smp::count_shared_writes(1);
            earliest_.store(deadline, std::memory_order_release);
        }
        else
        {
            publish_earliest_locked();
        }
    }
    wake_timer_owner(earlier);
    return true;
}

void SchedulerState::set_process_deadline(usize process_slot, u64 deadline)
{
    if (process_slot >= max_processes)
    {
        return;
    }
    const auto key = static_cast<u32>(deadline_thread_keys + process_slot);
    auto& queue = timer_queues_[process_slot % timer_queues_.size()];
    bool earlier;
    {
        const TimerLock::Guard guard{queue.lock};
        auto& timer = timers_[process_slot];
        if (deadline == DeadlineHeap<deadline_keys>::never)
        {
            queue.tree.remove(timer);
        }
        else
        {
            queue.tree.set(timer, {key}, deadline);
        }
        earlier = queue.publish();
    }
    // Publish before sampling the other heads. An earlier owner either
    // already limits idle or is responsible for interrupting admission.
    if (earlier)
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        earlier = deadline <= earliest_deadline();
        if (earlier)
        {
            smp::count_shared_writes(); // CPU 0 can be in an unbounded entry.
            smp::return_work[0].post_before_wake();
        }
    }
    wake_timer_owner(earlier);
}

u64 SchedulerState::deadline_of(u32 key)
{
    if (key < deadline_thread_keys)
    {
        auto& slot = slots_[key / max_threads_per_process];
        TaskHold hold{slot};
        if (!slot.visible())
        {
            return ~u64{};
        }
        const DeadlineLock::Guard guard{deadline_lock_};
        auto& node = indexed_thread(key).wait_deadline;
        return node.height ? node.key : ~u64{};
    }
    if (key >= deadline_keys)
    {
        return ~u64{};
    }
    const auto index = key - deadline_thread_keys;
    const TimerLock::Guard guard{timer_queues_[index % timer_queues_.size()].lock};
    const auto& node = timers_[index];
    return node.height ? node.key : ~u64{};
}

usize SchedulerState::expire_batch(u64 now, std::span<u16> processes)
{
    // Earlier arms publish their head and notify the timer owner. A
    // quiet pass needs neither the deadline lock nor the expiry batch.
    if (earliest_deadline() > now)
    {
        return 0;
    }
    static_assert(expiry_budget <= max_processes);
    usize written = 0;
    usize budget = expiry_budget;
    while (budget)
    {
        struct Due
        {
            u32 key{};
            DeadlineEntry entry{};
        };

        std::array<Due, 32> due{};
        usize count = 0;
        u64 late = 0;
        {
            const DeadlineLock::Guard guard{deadline_lock_};
            while (budget && count < due.size())
            {
                // Alternate with waiting threads. Rotate the first queue
                // so even a continuously rearmed zero key cannot monopolize a pass.
                const bool thread = deadlines_.root() && deadlines_.root()->minimum <= now;
                TimerQueue* timer{};
                std::optional<TimerLock::Guard> locked;
                if (!processes.empty() && (!thread || count % 2))
                {
                    for (usize i = 0; i < timer_queues_.size(); ++i)
                    {
                        auto& queue = timer_queues_[next_timer_queue_];
                        next_timer_queue_ = (next_timer_queue_ + 1) % timer_queues_.size();
                        if (queue.head.load(std::memory_order_acquire) > now)
                        {
                            continue;
                        }
                        locked.emplace(queue.lock);
                        if (queue.tree.root() && queue.tree.root()->minimum <= now)
                        {
                            timer = &queue;
                            break;
                        }
                        locked.reset();
                    }
                }
                auto& tree = timer ? timer->tree : deadlines_;
                auto* key = tree.first(now);
                if (!key)
                {
                    break;
                }
                const auto when = key->key;
                if (when != 0 && now - when > late)
                {
                    late = now - when;
                }
                due[count] = {key->value.key, key->value};
                tree.remove(*key);
                if (timer)
                {
                    timer->publish();
                }
                --budget;
                ++count;
            }
            publish_earliest_locked();
        }
        if (const auto cpu = smp::current_cpu(); cpu < smp::max_cpus && late / 1000 > 0)
        {
            auto& record = smp::evidence_cpus[cpu].deadline_late_max_us;
            if (late / 1000 > record.load(std::memory_order_relaxed))
            {
                record.store(static_cast<uptr>(late / 1000), std::memory_order_relaxed);
            }
        }
        u32 kicks = 0;
        for (usize i = 0; i < count; ++i)
        {
            const auto& item = due[i];
            if (item.key >= deadline_thread_keys)
            {
                if (written < processes.size())
                {
                    processes[written++] = static_cast<u16>(item.key - deadline_thread_keys);
                }
                continue;
            }
            // The tree already carried the full ticket. The claim checks it.
            const WaitTicket ticket{item.entry.owner, item.entry.thread, item.entry.generation, item.key};
            switch (item.entry.action)
            {
                case DeadlineAction::timeout:
                    static_cast<void>(complete_wait(ticket, WaitCompletion::timeout, WakeSource::timer, kicks));
                    break;
                case DeadlineAction::retry:
                    static_cast<void>(complete_wait(ticket, WaitCompletion::ready, WakeSource::timer, kicks));
                    break;
                case DeadlineAction::probe:
                    static_cast<void>(probe_wait(ticket));
                    break;
            }
        }
        notify_cpus(kicks);
        if (count < due.size())
        {
            break;
        }
    }
    return written;
}

bool SchedulerState::probe_wait(WaitTicket ticket, bool kick_owner)
{
    if (ticket.index >= max_thread_slots)
    {
        return false;
    }
    auto& slot = slots_[ticket.index / max_threads_per_process];
    smp::CpuId placed = no_cpu, owner = no_cpu;
    {
        TaskHold hold{slot};
        auto* thread = pending_wait_locked(slot, ticket);
        if (!thread || thread->probe)
        {
            return false;
        }
        thread->probe = true;
        // A stopped or frozen group keeps its probe until continue or thaw.
        if (thread->on_cpu == no_cpu)
        {
            placed = enqueue_locked(slot, *thread);
        }
        else if (kick_owner)
        {
            owner = thread->on_cpu;
        }
    }
    if (owner < smp::max_cpus && owner != smp::current_cpu())
    {
        smp::send_ipi(owner, smp::ipi_kick);
    }
    notify_cpu(placed);
    return true;
}

bool SchedulerState::complete_wait(WaitTicket ticket, WaitCompletion completion, WakeSource source)
{
    u32 kicks = 0;
    const bool completed = complete_wait(ticket, completion, source, kicks);
    notify_cpus(kicks);
    return completed;
}

void SchedulerState::notify_cpus(u32 kicks)
{
    for (smp::CpuId cpu = 0; kicks != 0 && cpu < smp::max_cpus; ++cpu, kicks >>= 1)
    {
        if ((kicks & 1U) != 0)
        {
            notify_cpu(cpu);
        }
    }
}

bool SchedulerState::wait_pending(WaitTicket ticket)
{
    if (ticket.index >= max_thread_slots)
    {
        return false;
    }
    auto& slot = slots_[ticket.index / max_threads_per_process];
    TaskHold hold{slot};
    return pending_wait_locked(slot, ticket) != nullptr;
}

ThreadControlBlock* SchedulerState::pending_wait_locked(ProcessSlot& slot, WaitTicket ticket)
{
    if (!live_wait_owner(slot, ticket.owner))
    {
        return nullptr;
    }
    auto& thread = slot.block().thread_slot(ticket.index % max_threads_per_process);
    if (thread.slot_state != ThreadSlotState::live || thread.tid != ticket.thread || thread.owner != ticket.owner
        || thread.state != ProcessState::blocked || !thread.wait_registration.pending(ticket))
    {
        return nullptr;
    }
    return &thread;
}

std::optional<WaitCompletion> SchedulerState::observe_wait(
    const ProcessControlBlock& process,
    const ThreadControlBlock& thread,
    WaitTicket ticket,
    ThreadWaitReason reason,
    std::optional<u64> key
) const
{
    return wait_snapshot(process, thread).observe(ticket, reason, key);
}

void SchedulerState::settle_waits(const ProcessControlBlock& process) const
{
    if (in_table(process))
    {
        TaskHold hold{const_cast<SchedulerState*>(this)->task_slot(process)};
    }
}

bool SchedulerState::complete_wait(WaitTicket ticket, WaitCompletion completion, WakeSource source, u32& kicks)
{
    return claim_wait(ticket, completion, source, kicks) == WaitClaim::won;
}

SchedulerState::WaitClaim SchedulerState::signal_wait(WaitTicket ticket, WaitCompletion cause, WaitCompletion* winner)
{
    const auto claim = claim_wait(ticket, cause, WakeSource::thread);
    if (winner && claim != WaitClaim::stale)
    {
        *winner = cause;
    }
    return claim;
}

SchedulerState::WaitClaim SchedulerState::claim_wait(
    WaitTicket ticket,
    WaitCompletion& completion,
    WakeSource source,
    u32& kicks
)
{
    // O(1): the ticket names the waiter's slot; a reused slot holds another
    // tid, and the task lock alone decides (spec 4.2). A registration armed
    // outside register_current_wait has no slot: it is found under the
    // kernel lock.
    ProcessSlot* slot = nullptr;
    if (ticket.index != invalid_thread_index)
    {
        if (ticket.index >= max_thread_slots)
        {
            return WaitClaim::stale;
        }
        slot = &slots_[ticket.index / max_threads_per_process];
    }
    else
    {
        smp::check_bkl("SchedulerState::complete_wait");
        slot = visible_slot(ticket.owner);
        if (!slot)
        {
            return WaitClaim::stale;
        }
    }
    smp::CpuId placed = no_cpu;
    {
        TaskHold hold{*slot};
        if (!live_wait_owner(*slot, ticket.owner))
        {
            return WaitClaim::stale;
        }
        const auto& process = slot->block();
        auto index =
            ticket.index == invalid_thread_index ? directory_.lookup(ticket.thread) : std::optional<u32>{ticket.index};
        auto* thread = index && *index / max_threads_per_process == slot->number
                           ? &slot->block().thread_slot(*index % max_threads_per_process)
                           : nullptr;
        if (!thread || thread->slot_state != ThreadSlotState::live || thread->tid != ticket.thread
            || thread->owner != ticket.owner || process.pid() != ticket.owner || process.state_ == ProcessState::zombie
            || process.state_ == ProcessState::exited || thread->wait_registration.ticket() != ticket)
        {
            return WaitClaim::stale;
        }
        if (thread->wait_registration.completion() != WaitCompletion::none)
        {
            completion = thread->wait_registration.completion();
            return WaitClaim::completed;
        }
        if (thread->state != ProcessState::blocked || !thread->wait_registration.complete(ticket, completion, source))
        {
            return WaitClaim::stale;
        }
        if (completion == WaitCompletion::ready || completion == WaitCompletion::timeout)
        {
            count_wake(thread->wait_registration.source());
        }
        // The wait's deadline goes with it (task -> deadline). A sleep's own
        // record (native_deadline) is the owner's: its resume settles it.
        forget_wait_deadline_locked(process.thread_index(*thread));
        thread->completed_reason = thread->wait_reason;
        thread->completed_key = thread->wait_key;
        thread->wait_reason = ThreadWaitReason::none;
        thread->wait_key = 0;
        thread->probe = false;
        thread->state = ProcessState::runnable;
        if (thread->on_cpu == 0 && readiness_park(thread->completed_reason, thread->completed_key))
        {
            smp::return_work[0].post();
        }
        // A parked waiter is queued now; an armed one by its put_prev.
        if (thread->on_cpu == no_cpu)
        {
            using R = ThreadWaitReason;
            const auto reason = thread->completed_reason;
            const bool ipc = completion == WaitCompletion::ready && source == WakeSource::thread
                             && (reason == R::pipe_read || reason == R::pipe_write || reason == R::tcp_stream
                                 || reason == R::udp_receive);
            placed = enqueue_locked(*slot, *thread, false, ipc);
        }
    }
    if (placed < smp::max_cpus)
    {
        kicks |= u32{1} << placed;
    }
    return WaitClaim::won;
}

void SchedulerState::count_wake(WakeSource source)
{
    const auto cpu = smp::current_cpu();
    if (cpu < smp::max_cpus)
    {
        smp::detail::owner_add(wakes_[cpu].counts[static_cast<usize>(source)]);
    }
}

u64 SchedulerState::wakes(WakeSource source) const
{
    u64 total = 0;
    for (const auto& cpu : wakes_)
    {
        total += cpu.counts[static_cast<usize>(source)].load(std::memory_order_relaxed);
    }
    return total;
}

void SchedulerState::wake_waiters(ThreadWaitReason reason, u64 key, WakeSource source)
{
    // Provider locks are dropped before entering the reverse index.
    using R = ThreadWaitReason;
    if (reason == R::pipe_read || reason == R::pipe_write || reason == R::udp_receive || reason == R::tcp_stream
        || reason == R::pty_read || reason == R::pty_write
        || (reason == R::device_read
            && ((key >> 56) == (timerfd_wait_key({}) >> 56) || (key >> 56) == (inotify_wait_key({}) >> 56)
                || (key >> 16) == (route_wait_key(0) >> 16) || (key >> 56) == (mqueue_wait_key({}, false) >> 56))))
    {
        announce_channel(reason, key, source);
    }
    // Serials come from one counter, so a sample that shows this serial or a
    // later one also shows the condition committed before it.
    u32 serial{};
    if constexpr (!smp::concurrent_locks && !__STDC_HOSTED__)
    {
        // One CPU, interrupts masked; i386 has no XADD.
        serial = wake_serial_.load(std::memory_order_relaxed) + 1;
        wake_serial_.store(serial, std::memory_order_relaxed);
    }
    else
    {
        serial = wake_serial_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    smp::count_shared_writes(2);
    wake_sequences_[wake_sequence_bucket(reason, key)].store(serial, std::memory_order_release);
    if ((!smp::concurrent_locks
         && (reason == R::pipe_read || reason == R::pipe_write || reason == R::udp_receive || reason == R::tcp_stream)
         && !wait_channels_.interested(static_cast<u8>(reason), key))
        || wait_channels_.wake_empty(static_cast<u8>(reason), key))
    {
        return;
    }
    std::array<WaitHashTicket, WaitChannels::wake_batch> batch{};
    u64 cutoff{};
    for (;;)
    {
        // Detached under the bucket lock, completed after releasing it
        // (bucket -> task never nests). A wait that completed or re-armed
        // since it linked the entry does not match.
        const auto taken = wait_channels_.take(static_cast<u8>(reason), key, batch, cutoff);
        cutoff = taken.cutoff;
        u32 kicks = 0;
        for (usize i = 0; i < taken.count; ++i)
        {
            wake_linked(batch[i], source, kicks);
        }
        notify_cpus(kicks);
        if (!taken.more)
        {
            break;
        }
    }
}

usize SchedulerState::probe_poll_waiters()
{
    usize probed = 0;
    const TableHold table{task_table_};
    for (auto slot_index : occupied_slots())
    {
        auto& slot = slots_[slot_index];
        if (slot.state() != ProcessLifecycle::live)
        {
            continue;
        }
        u32 placed = 0;
        {
            TaskGuard guard{slot};
            auto& process = slot.block();
            if (process.execution() != ProcessExecution::user_process || process.job_.stopped
                || slot.flagged(RunFlag::frozen))
            {
                continue;
            }
            for (auto& thread : process.live_threads())
            {
                if (!thread.native_active || thread.state != ProcessState::blocked || thread.probe
                    || thread.wait_reason != ThreadWaitReason::poll || !thread.wait_registration.active()
                    || thread.on_cpu != no_cpu || thread.queued_cpu != no_cpu)
                {
                    continue;
                }
                thread.probe = true;
                if (const auto cpu = enqueue_locked(slot, thread); cpu != no_cpu)
                {
                    placed |= 1u << cpu;
                    ++probed;
                }
                else
                {
                    thread.probe = false;
                }
            }
        }
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if ((placed & (1u << cpu)) != 0)
            {
                notify_cpu(cpu);
            }
        }
    }
    return probed;
}

bool SchedulerState::live_recipient(ProcessId session, ProcessId group, ProcessId leaving)
{
    const TableHold table{task_table_};
    for (const auto& member : process_range())
    {
        if (member.pid() != leaving && member.session_id() == session && member.process_group_id() == group
            && member.live_count())
        {
            return true;
        }
    }
    return false;
}

PtyField* SchedulerState::watch_pty(private_pty::Handle master, u64 generation, PtyField::Revoke revoke)
{
    smp::check_held(tty_lock_, "SchedulerState::watch_pty");
    const auto* target = pty_transport_.terminal(master.slot, master.generation);
    const private_pty::Handle slave{master.slot, master.generation, private_pty::Side::slave};
    if (!target || !pty_transport_.open_count(slave) || !target->session || !target->foreground
        || tty::hides_line(target->termios))
    {
        return nullptr;
    }
    // Publish before sampling membership under task_table and task. A
    // departing member either sees the watch or is gone from this sample.
    pty_field_.foreground.store(static_cast<u32>(target->foreground), std::memory_order_relaxed);
    if (!live_recipient(target->session, target->foreground))
    {
        pty_field_.foreground.store(0, std::memory_order_relaxed);
        return nullptr;
    }
    pty_field_.terminal = {static_cast<u16>(master.slot + 1), master.generation};
    pty_field_.session = target->session;
    pty_field_.generation = generation;
    pty_field_.revoke = revoke;
    return &pty_field_;
}

void SchedulerState::revoke_pty(TerminalRef ref, PtyNotification& notice)
{
    if (pty_field_.terminal == ref && pty_field_.foreground.load(std::memory_order_relaxed))
    {
        notice.wake = pty_field_.revoke(pty_field_.generation);
        pty_field_.foreground.store(0, std::memory_order_relaxed);
    }
}

void SchedulerState::leave_pty_group(const ProcessControlBlock& process, PtyNotification& notice)
{
    if (pty_field_.watches(process.process_group_id())
        && !live_recipient(pty_field_.session, process.process_group_id(), process.pid()))
    {
        revoke_pty(pty_field_.terminal, notice);
    }
}

// clang-format off: the order of these includes matters
#include "console_input.inc"
#include "job_control.inc"
#include "group_transition.inc"
// clang-format on

Status SchedulerState::close_shutdown_admission()
{
    const OfdTableLock::Guard table(ofd_table_);
    if (shutdown_admission_closed_)
    {
        return Status::denied("scheduler shutdown admission was already closed");
    }
    if (active_unix_receives_ || active_descriptor_reservations_ || resource_drain_report_.active)
    {
        return Status::busy("prepared resource operation prevents shutdown admission closure");
    }
    shutdown_admission_closed_ = true;
    return {};
}

} // namespace ok::sched
