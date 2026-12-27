#pragma once

#include "ok/sched/child_exit.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/user/native_signal_action.hpp"

namespace ok::user::native
{

// Stable private owner state. Never retain a PCB, TCB or pending-ticket pointer.
struct ChildExitLineage
{
    sched::ProcessId parent{};
    u64 parent_epoch{};
    sched::ThreadId parent_tid{};
    sched::ChildExitStatus leader_cause{};
};

template <abi::linux_user::Profile Profile>
struct ChildExitLifecycle
{
    using Actions = SignalActionCodec<Profile>;

    struct Completion
    {
        sched::ProcessId child{}, parent{};
        sched::ThreadId parent_tid{};
        u64 parent_epoch{};
        u32 uid{};
        sched::ChildExitStatus notification{}, wait_cause{};
        bool published{}, qualified_parent{}, notify{}, autoreap{}, consumed{};
    };

    struct Adoption
    {
        sched::ProcessId from{}, to{};
        u64 from_epoch{}, to_epoch{};
        sched::ThreadId to_tid{};
        StaticVector<u32, sched::max_process_children> live_children{};
    };
    enum class Notification : u8
    {
        skipped,
        queued,
        coalesced
    };

    [[nodiscard]] static bool completed(const sched::ProcessControlBlock& process)
    {
        return process.departed();
    }

    template <typename Lookup>
    [[nodiscard]] static Status prepare_adoption(
        sched::SchedulerState& scheduler,
        sched::ProcessId from,
        Lookup&& lookup,
        Adoption& out
    )
    {
        out = {};
        const auto to = scheduler.user_adoption_target(from);
        if (!to)
        {
            return Status::success();
        }
        const auto* source = scheduler.find(from);
        const auto* target = scheduler.find(to);
        if (!source || !target)
        {
            return Status::fault("init adoption owner missing");
        }
        if (source->children().empty())
        {
            return Status::success();
        }
        auto* old_owner = lookup(from);
        auto* new_owner = lookup(to);
        if (!owns(old_owner, from) || !owns(new_owner, to))
        {
            return Status::fault("init adoption signal owner missing");
        }
        const auto target_tid = scheduler.live_native_tid(*target);
        if (!target_tid)
        {
            return Status::fault("init adoption has no live signal thread");
        }
        Adoption next{};
        next.from = from;
        next.to = to;
        next.from_epoch = old_owner->epoch;
        next.to_epoch = new_owner->epoch;
        next.to_tid = target_tid;
        for (const auto id : source->children())
        {
            const auto* child = scheduler.find(id);
            if (!child || child->parent_pid() != from)
            {
                return Status::fault("init adoption child link missing");
            }
            if (child->execution() != sched::ProcessExecution::user_process || completed(*child))
            {
                continue;
            }
            if (child->created())
            {
                return Status::busy("unpublished child cannot be adopted");
            }
            auto* owner = lookup(id);
            if (!owns(owner, id) || owner->lineage.parent != from || owner->lineage.parent_epoch != old_owner->epoch)
            {
                return Status::fault("init adoption child lineage missing");
            }
            if (auto status = next.live_children.push_back(id); !status)
            {
                return status;
            }
        }
        out = next;
        return Status::success();
    }

    template <typename Lookup>
    [[nodiscard]] static Status commit_adoption(
        sched::SchedulerState& scheduler,
        const Adoption& adoption,
        Lookup&& lookup
    )
    {
        if (!adoption.to)
        {
            return Status::success();
        }
        const auto* target = scheduler.find(adoption.to);
        auto* new_owner = lookup(adoption.to);
        if (!target || completed(*target) || !owns(new_owner, adoption.to) || new_owner->epoch != adoption.to_epoch
            || !adoption.to_tid || !scheduler.live_native_tid(*target, adoption.to_tid))
        {
            return Status::fault("init adoption target changed");
        }
        // Resolve each target link once before changing any lineage.
        std::array<u32, sched::max_processes / 32> links{};
        for (const auto id : target->children())
        {
            const auto* child = scheduler.find(id);
            if (!child || child->parent_pid() != adoption.to)
            {
                return Status::fault("init adoption target link changed");
            }
            const auto slot = child->process_slot();
            const auto bit = u32{1} << (slot % 32);
            auto& word = links[slot / 32];
            if (word & bit)
            {
                return Status::fault("duplicate init child link");
            }
            word |= bit;
        }
        for (const auto id : adoption.live_children)
        {
            const auto* child = scheduler.find(id);
            auto* owner = lookup(id);
            if (!child || child->parent_pid() != adoption.to || completed(*child) || !owns(owner, id)
                || owner->lineage.parent != adoption.from || owner->lineage.parent_epoch != adoption.from_epoch)
            {
                return Status::fault("init adoption transition changed");
            }
            const auto slot = child->process_slot();
            const auto bit = u32{1} << (slot % 32);
            auto& word = links[slot / 32];
            if (!(word & bit))
            {
                return Status::fault("init adoption target link changed");
            }
            word &= ~bit;
        }
        for (const auto id : adoption.live_children)
        {
            auto* owner = lookup(id);
            owner->lineage.parent = adoption.to;
            owner->lineage.parent_epoch = adoption.to_epoch;
            owner->lineage.parent_tid = adoption.to_tid;
        }
        return Status::success();
    }

    template <typename Owner>
    [[nodiscard]] static bool owns(const Owner* owner, sched::ProcessId pid)
    {
        if (!owner || owner->pid != pid || !owner->epoch)
        {
            return false;
        }
        const auto identity = owner->shared.identity();
        return identity.process == pid && identity.thread == pid && identity.generation == owner->epoch;
    }

    template <typename Lookup>
    [[nodiscard]] static Status inherit(
        sched::SchedulerState& scheduler,
        sched::ProcessId parent,
        sched::ThreadId caller,
        sched::ProcessId child,
        Lookup&& lookup
    )
    {
        const auto* process = scheduler.staged_fork(parent, child);
        const auto* source = scheduler.find(parent);
        auto* from = lookup(parent);
        auto* to = lookup(child);
        if (!process || process->parent_pid() != parent || !process->created() || !source || !caller
            || !scheduler.live_native_tid(*source, caller) || !owns(from, parent) || !owns(to, child))
        {
            return Status::fault("private child lineage fork owner");
        }
        to->lineage = {parent, from->epoch, caller, {}};
        return Status::success();
    }

    template <typename Lookup, typename RealBlocked>
    [[nodiscard]] static Status prepare(
        sched::SchedulerState& scheduler,
        sched::ProcessId pid,
        sched::ChildExitStatus cause,
        Lookup&& lookup,
        RealBlocked&& real_blocked,
        Completion& out
    )
    {
        out = {};
        const auto* child = scheduler.find(pid);
        if (!child)
        {
            return Status::not_found("private child completion owner");
        }
        if (completed(*child))
        {
            return Status::already_exists("private child completion repeated");
        }
        if (!cause.valid(Actions::max_signal))
        {
            return Status::invalid_argument("private child completion cause");
        }
        Completion next{};
        next.child = pid;
        next.parent = child->parent_pid();
        next.uid = child->credentials().uid;
        next.notification = next.wait_cause = cause;
        if (child->created() || child->resources().personality != sched::UserPersonality::linux)
        {
            out = next;
            return Status::success();
        }
        next.published = true;
        const auto* owner = lookup(pid);
        if (!owns(owner, pid))
        {
            return Status::fault("private child completion signal owner");
        }
        if (owner->lineage.leader_cause != sched::ChildExitStatus{})
        {
            if (!owner->lineage.leader_cause.valid(Actions::max_signal))
            {
                return Status::fault("private child completion saved cause");
            }
            next.notification = owner->lineage.leader_cause;
        }
        if (!next.parent)
        {
            out = next;
            return Status::success();
        }
        const auto* parent = scheduler.find(next.parent);
        if (!parent || completed(*parent))
        {
            return Status::fault("private child completion parent missing");
        }
        // Native-personality parents retain their established wait contract.
        // They are not Linux signal recipients, even after a child execs musl.
        if (parent->resources().personality != sched::UserPersonality::linux)
        {
            out = next;
            return Status::success();
        }
        const auto* recipient = lookup(next.parent);
        if (!owns(recipient, next.parent) || owner->lineage.parent != next.parent
            || owner->lineage.parent_epoch != recipient->epoch)
        {
            return Status::fault("private child completion parent lineage");
        }
        usize links = 0;
        for (const auto id : parent->children())
        {
            links += id == pid;
        }
        const auto* thread = scheduler.find_thread(next.parent, owner->lineage.parent_tid);
        if (links != 1 || !thread || !scheduler.live_native_tid(*parent, thread->tid))
        {
            return Status::fault("private child completion named parent thread");
        }
        next.parent_epoch = recipient->epoch;
        next.parent_tid = thread->tid;
        next.qualified_parent = true;
        const auto* action = recipient->table.find(Actions::child_signal);
        if (!action)
        {
            return Status::fault("private child completion disposition");
        }
        const bool ignored = action->handler == sched::SignalAction::ignored_handler;
        next.autoreap = ignored || (action->flags & Actions::no_child_wait);
        const auto* real = real_blocked(*thread);
        next.notify = !ignored
                      && (action->handler != sched::SignalAction::default_handler
                          || thread->native_signal_mask.contains(Actions::child_signal)
                          || (real && real->contains(Actions::child_signal)));
        out = next;
        return Status::success();
    }

    // During an orphan pass the task table keeps parent lists stable.
    // Several continued siblings need the same link validation.
    struct JobLinks
    {
        std::array<u8, sched::max_processes> counts{};
        std::array<u32, sched::max_processes / 32> visited{};

        bool unique(
            sched::SchedulerState& scheduler,
            const sched::ProcessControlBlock& parent,
            const sched::ProcessControlBlock& child
        )
        {
            const auto slot = parent.process_slot();
            const auto bit = u32{1} << (slot % 32);
            auto& word = visited[slot / 32];
            if (!(word & bit))
            {
                word |= bit;
                for (const auto id : parent.children())
                {
                    if (const auto* linked = scheduler.find(id); linked && linked->parent_pid() == parent.pid())
                    {
                        auto& n = counts[linked->process_slot()];
                        if (n < 2)
                        {
                            ++n;
                        }
                    }
                }
            }
            return counts[child.process_slot()] == 1;
        }
    };

    // CLD_STOPPED or CLD_CONTINUED (Linux do_notify_parent_cldstop). Lineage
    // and ownership are validated as prepare does. Only a Linux child of a
    // Linux parent notifies, and only when SIGCHLD is caught or blocked by the
    // parent's lineage thread, not SIG_IGN and without SA_NOCLDSTOP. `status`
    // already carries the signal in the parent's numbering.
    template <typename Lookup, typename RealBlocked>
    [[nodiscard]] static Status notify_job_state(
        sched::SchedulerState& scheduler,
        sched::ProcessId pid,
        sched::ChildExitStatus status,
        Lookup&& lookup,
        RealBlocked&& real_blocked,
        Notification& notification,
        JobLinks* checked = nullptr
    )
    {
        notification = Notification::skipped;
        const auto* child = scheduler.find(pid);
        if (!child || completed(*child))
        {
            return Status::not_found("private child job state owner");
        }
        if ((status.code() != 5 && status.code() != 6) || !status.valid(Actions::max_signal))
        {
            return Status::invalid_argument("private child job state cause");
        }
        if (child->created() || child->resources().personality != sched::UserPersonality::linux || !child->parent_pid())
        {
            return Status::success();
        }
        const auto* parent = scheduler.find(child->parent_pid());
        if (!parent || completed(*parent))
        {
            return Status::fault("private child job state parent missing");
        }
        if (parent->resources().personality != sched::UserPersonality::linux)
        {
            return Status::success();
        }
        const auto* owner = lookup(pid);
        auto* recipient = lookup(child->parent_pid());
        if (!owns(owner, pid) || !owns(recipient, child->parent_pid()) || owner->lineage.parent != child->parent_pid()
            || owner->lineage.parent_epoch != recipient->epoch)
        {
            return Status::fault("private child job state lineage");
        }
        usize links = 0;
        if (checked)
        {
            links = checked->unique(scheduler, *parent, *child);
        }
        else
        {
            for (const auto id : parent->children())
            {
                links += id == pid;
            }
        }
        const auto* thread = scheduler.find_thread(child->parent_pid(), owner->lineage.parent_tid);
        if (links != 1 || !thread || !scheduler.live_native_tid(*parent, thread->tid))
        {
            return Status::fault("private child job state named parent thread");
        }
        const auto* action = recipient->table.find(Actions::child_signal);
        if (!action)
        {
            return Status::fault("private child job state disposition");
        }
        if (action->handler == sched::SignalAction::ignored_handler || (action->flags & Actions::no_child_stop))
        {
            return Status::success();
        }
        const auto* real = real_blocked(*thread);
        if (action->handler == sched::SignalAction::default_handler
            && !thread->native_signal_mask.contains(Actions::child_signal)
            && !(real && real->contains(Actions::child_signal)))
        {
            return Status::success();
        }
        const auto result =
            recipient->shared.enqueue_child_exit(status, static_cast<u32>(pid), child->credentials().uid);
        using QueueResult = decltype(result);
        if (result == QueueResult::queued)
        {
            notification = Notification::queued;
        }
        else if (result == QueueResult::coalesced)
        {
            notification = Notification::coalesced;
        }
        else
        {
            return Status::fault("private child job state pending capacity");
        }
        return Status::success();
    }

    template <typename Lookup>
    [[nodiscard]] static Status commit(
        sched::SchedulerState& scheduler,
        Completion& completion,
        Lookup&& lookup,
        Notification& notification
    )
    {
        notification = Notification::skipped;
        if (completion.consumed)
        {
            return Status::already_exists("private child completion already committed");
        }
        // A failed commit is terminal for this serialized service operation.
        completion.consumed = true;
        const auto* child = scheduler.find(completion.child);
        if (!child || !completed(*child) || child->parent_pid() != completion.parent)
        {
            return Status::fault("private child completion transition missing");
        }
        if (!completion.published || !completion.parent)
        {
            return Status::success();
        }
        const auto* parent = scheduler.find(completion.parent);
        if (!parent || completed(*parent))
        {
            return Status::fault("private child completion parent changed");
        }
        if (!completion.qualified_parent)
        {
            return parent->resources().personality != sched::UserPersonality::linux && !completion.notify
                           && !completion.autoreap && !completion.parent_tid && !completion.parent_epoch
                       ? Status::success()
                       : Status::fault("private child completion parent policy changed");
        }
        auto* recipient = lookup(completion.parent);
        if (!parent || completed(*parent) || !owns(recipient, completion.parent)
            || recipient->epoch != completion.parent_epoch)
        {
            return Status::fault("private child completion parent changed");
        }
        usize links = 0;
        for (const auto id : parent->children())
        {
            links += id == completion.child;
        }
        if (links != 1)
        {
            return Status::fault("private child completion child link changed");
        }
        if (completion.notify)
        {
            const auto result = recipient->shared.enqueue_child_exit(
                completion.notification,
                static_cast<u32>(completion.child),
                completion.uid
            );
            using QueueResult = decltype(result);
            if (result == QueueResult::queued)
            {
                notification = Notification::queued;
            }
            else if (result == QueueResult::coalesced)
            {
                notification = Notification::coalesced;
            }
            else
            {
                return Status::fault("private child completion pending capacity");
            }
        }
        if (completion.autoreap)
        {
            return scheduler.detach_completed_child_to_reaper(completion.parent, completion.child);
        }
        return Status::success();
    }

    template <typename Lookup>
    [[nodiscard]] static Status rebind(
        sched::SchedulerState& scheduler,
        sched::ProcessId pid,
        sched::ThreadId departed,
        sched::ThreadId replacement,
        Lookup&& lookup
    )
    {
        const auto* parent = scheduler.find(pid);
        const auto* owner = lookup(pid);
        if (!parent || completed(*parent) || !owns(owner, pid) || !replacement
            || !scheduler.live_native_tid(*parent, replacement))
        {
            return Status::fault("private child lineage replacement owner");
        }
        // Validate the complete batch before editing any child lineage.
        for (const auto child_pid : parent->children())
        {
            const auto* child = scheduler.find(child_pid);
            if (!child || child->parent_pid() != pid)
            {
                return Status::fault("private child lineage child link");
            }
            if (completed(*child))
            {
                continue;
            }
            const auto* state = lookup(child_pid);
            if (!state && child->resources().personality != sched::UserPersonality::linux)
            {
                continue;
            }
            if (!owns(state, child_pid) || state->lineage.parent != pid || state->lineage.parent_epoch != owner->epoch)
            {
                return Status::fault("private child lineage replacement child");
            }
        }
        for (const auto child_pid : parent->children())
        {
            const auto* child = scheduler.find(child_pid);
            if (completed(*child))
            {
                continue;
            }
            auto* state = lookup(child_pid);
            if (!state)
            {
                continue;
            }
            if (!departed || state->lineage.parent_tid == departed)
            {
                state->lineage.parent_tid = replacement;
            }
        }
        return Status::success();
    }

    template <typename Lookup>
    [[nodiscard]] static Status thread_exited(
        sched::SchedulerState& scheduler,
        sched::ProcessId pid,
        sched::ThreadId tid,
        sched::ChildExitStatus cause,
        Lookup&& lookup
    )
    {
        const auto* process = scheduler.find(pid);
        const auto* thread = scheduler.find_thread(pid, tid);
        auto* owner = lookup(pid);
        if (!process || !thread || thread->slot_state != sched::ThreadSlotState::exited || !owns(owner, pid)
            || !cause.valid(Actions::max_signal))
        {
            return Status::fault("private child lineage thread completion");
        }
        if (tid == pid)
        {
            if (owner->lineage.leader_cause.valid(Actions::max_signal))
            {
                return Status::already_exists("private child leader cause repeated");
            }
            owner->lineage.leader_cause = cause;
        }
        const auto replacement = scheduler.live_native_tid(*process);
        return replacement ? rebind(scheduler, pid, tid, replacement, lookup) : Status::success();
    }

    template <typename Lookup>
    [[nodiscard]] static Status exec_committed(sched::SchedulerState& scheduler, sched::ProcessId pid, Lookup&& lookup)
    {
        auto* owner = lookup(pid);
        if (!owns(owner, pid))
        {
            return Status::fault("private child lineage exec owner");
        }
        if (auto status = rebind(scheduler, pid, 0, pid, lookup); !status)
        {
            return status;
        }
        owner->lineage.leader_cause = {};
        return Status::success();
    }
};

// Cleanup and transition failures cannot publish an event or detach a child.
template <typename Cleanup, typename Transition, typename Commit>
[[nodiscard]] Status child_exit_transaction(Cleanup&& cleanup, Transition&& transition, Commit&& commit)
{
    if (auto status = cleanup(); !status)
    {
        return status;
    }
    if (auto status = transition(); !status)
    {
        return status;
    }
    return commit();
}

} // namespace ok::user::native
