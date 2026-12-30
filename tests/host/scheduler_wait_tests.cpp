#include "../kernel/model/task_frames.hpp"
#include "ok/sched/scheduler.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <type_traits>

using namespace ok;
using namespace ok::sched;
static usize checks;
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

struct Fixture
{
    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};

    ProcessId create()
    {
        auto process = scheduler.create_process("wait-owner", context);
        CHECK(process);
        CHECK(scheduler.set_runnable(process.value()));
        return process.value();
    }

    WaitTicket wait(ProcessId pid, ThreadWaitReason reason = ThreadWaitReason::poll, u64 key = 17)
    {
        CHECK(scheduler.activate(pid));
        auto* thread = scheduler.current_thread();
        CHECK(thread && thread->owner == pid);
        auto ticket = scheduler.register_current_wait(reason, key);
        CHECK(ticket);
        CHECK(thread->wait_registration.pending(ticket.value()));
        CHECK(thread->state == ProcessState::blocked);
        return ticket.value();
    }
};

void test_identity_rearm_and_completion_order()
{
    Fixture f;
    CHECK(!f.scheduler.current_thread());
    CHECK(!f.scheduler.register_current_wait(ThreadWaitReason::none, 0));
    CHECK(!f.scheduler.register_current_wait(ThreadWaitReason::poll, 0));
    const auto owner = f.create(), other = f.create();
    const auto ticket = f.wait(owner, ThreadWaitReason::pipe_read, 17);
    auto* thread = f.scheduler.find_thread(ticket.owner, ticket.thread);
    CHECK(thread && f.scheduler.current_thread() == thread);
    CHECK(f.scheduler.register_current_wait(ThreadWaitReason::poll, 18).status().code() == StatusCode::busy);
    auto forged = ticket;
    forged.owner = other;
    CHECK(!f.scheduler.complete_wait(forged, WaitCompletion::ready));
    forged = ticket;
    forged.thread = f.scheduler.find(other)->leader().tid;
    CHECK(!f.scheduler.complete_wait(forged, WaitCompletion::ready));
    forged = ticket;
    ++forged.generation;
    CHECK(!f.scheduler.complete_wait(forged, WaitCompletion::timeout));
    CHECK(thread->wait_registration.pending(ticket));
    // A matching registration alone cannot arm a retired thread's slot.
    thread->slot_state = ThreadSlotState::exited;
    CHECK(!f.scheduler.arm_wait_deadline(ticket, 1));
    thread->slot_state = ThreadSlotState::live;
    CHECK(thread->native_deadline.arm(10, 0, 20, false));
    const auto key = f.scheduler.find(ticket.owner)->thread_index(*thread);
    CHECK(f.scheduler.arm_wait_deadline(ticket, 30));
    CHECK(f.scheduler.deadline_of(key) == 30 && f.scheduler.earliest_deadline() == 30);
    f.scheduler.wake_waiters(ThreadWaitReason::pipe_read, 17);
    CHECK(thread->wait_registration.completion() == WaitCompletion::ready);
    // The wait's heap key goes with it; the sleep record is the owner's.
    CHECK(f.scheduler.deadline_of(key) == DeadlineHeap<deadline_keys>::never);
    CHECK(f.scheduler.earliest_deadline() == DeadlineHeap<deadline_keys>::never);
    CHECK(thread->native_deadline.armed());
    thread->native_deadline.cancel();
    CHECK(thread->state == ProcessState::runnable && thread->wait_reason == ThreadWaitReason::none);
    CHECK(thread->wait_key == 0 && !thread->wait_registration.pending(ticket));
    CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::timeout));
    CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::cancelled));
    using Claim = SchedulerState::WaitClaim;
    CHECK(f.scheduler.signal_wait(ticket) == Claim::completed);
    CHECK(thread->wait_registration.completion() == WaitCompletion::ready);
    auto previous = ticket;
    for (usize iteration = 0; iteration < 64; ++iteration)
    {
        const auto next = f.wait(owner);
        CHECK(next.generation > previous.generation);
        CHECK(f.scheduler.signal_wait(previous) == Claim::stale);
        CHECK(!f.scheduler.complete_wait(previous, WaitCompletion::ready));
        CHECK(!f.scheduler.complete_wait(previous, WaitCompletion::timeout));
        const auto first = iteration % 2 ? WaitCompletion::timeout : WaitCompletion::ready;
        const auto second = iteration % 2 ? WaitCompletion::ready : WaitCompletion::timeout;
        CHECK(f.scheduler.complete_wait(next, first));
        CHECK(!f.scheduler.complete_wait(next, second));
        CHECK(f.scheduler.signal_wait(next) == Claim::completed);
        CHECK(thread->wait_registration.completion() == first);
        previous = next;
    }
    const auto interrupted = f.wait(owner, ThreadWaitReason::device_read);
    CHECK(f.scheduler.signal_wait(interrupted) == Claim::won);
    CHECK(!f.scheduler.complete_wait(interrupted, WaitCompletion::ready));
    const auto cancelled = f.wait(owner);
    CHECK(f.scheduler.complete_wait(cancelled, WaitCompletion::cancelled));
    CHECK(!f.scheduler.complete_wait(cancelled, WaitCompletion::ready));
    CHECK(f.scheduler.signal_wait(cancelled) == Claim::completed);
    const auto administrative = f.wait(owner);
    CHECK(f.scheduler.set_runnable(owner));
    CHECK(!f.scheduler.complete_wait(administrative, WaitCompletion::timeout));
    CHECK(!thread->wait_registration.pending(administrative));
}

void test_identity_retirement()
{
    Fixture f;
    static ProcessId retired;
    f.scheduler.set_identity_retirement([](ProcessId pid) { retired = pid; });
    const auto owner = f.create();
    CHECK(f.scheduler.set_credentials(owner, user::default_user_credentials()));
    CHECK(!retired);
    CHECK(f.scheduler.set_credentials(owner, user::root_credentials()) && retired == owner);
    retired = 0;
    CHECK(f.scheduler.replace_image(owner, f.context, {}) && retired == owner);
    retired = 0;
    CHECK(f.scheduler.terminate_process(owner, 9) && retired == owner);
}

void test_stable_slots_and_lifecycle()
{
    Fixture f;
    const auto before = f.create(), owner = f.create(), after = f.create();
    const auto ticket = f.wait(owner);
    const auto old_address = reinterpret_cast<uptr>(f.scheduler.find(owner));
    CHECK(f.scheduler.exit_process(before, 0));
    CHECK(f.scheduler.reap_process(before));
    CHECK(f.scheduler.find(owner) && f.scheduler.find(after));
    // Reaping another process moves nothing.
    CHECK(reinterpret_cast<uptr>(f.scheduler.find(owner)) == old_address);
    CHECK(f.scheduler.find_thread(ticket.owner, ticket.thread)->wait_registration.pending(ticket));
    CHECK(f.scheduler.complete_wait(ticket, WaitCompletion::ready));
    const auto exiting = f.wait(owner);
    CHECK(f.scheduler.exit_process(owner, 42));
    CHECK(!f.scheduler.complete_wait(exiting, WaitCompletion::ready));
    CHECK(!f.scheduler.find_thread(exiting.owner, exiting.thread)->wait_registration.pending(exiting));
    CHECK(f.scheduler.reap_process(owner));
    CHECK(!f.scheduler.complete_wait(exiting, WaitCompletion::timeout));
    const auto replacement = f.create();
    CHECK(replacement != owner);
    const auto replacement_wait = f.wait(replacement);
    CHECK(!f.scheduler.complete_wait(exiting, WaitCompletion::ready));
    CHECK(f.scheduler.complete_wait(replacement_wait, WaitCompletion::ready));
}

void test_current_thread_exec_and_fork()
{
    Fixture f;
    const auto parent = f.create();
    const auto first_tid = f.scheduler.find(parent)->leader().tid;
    const auto second = f.scheduler.create_thread(parent, f.context);
    CHECK(second);
    CHECK(f.scheduler.activate(parent));
    CHECK(f.scheduler.current_tid(0) == first_tid);
    CHECK(f.scheduler.activate(parent));
    CHECK(f.scheduler.current_tid(0) == second.value());
    auto second_wait = f.scheduler.register_current_wait(ThreadWaitReason::poll, 23);
    CHECK(second_wait && second_wait.value().thread == second.value());
    CHECK(f.scheduler.find_thread(parent, first_tid)->state == ProcessState::runnable);
    CHECK(f.scheduler.find(parent)->state() != ProcessState::blocked);
    CHECK(f.scheduler.activate(parent));
    CHECK(f.scheduler.current_thread()->tid == first_tid);
    const auto child = f.scheduler.fork_process(parent);
    CHECK(child);
    auto& child_thread = f.scheduler.find(child.value())->leader();
    CHECK(child_thread.tid != first_tid && child_thread.owner == child.value());
    CHECK(!child_thread.wait_registration.pending(second_wait.value()));
    CHECK(child_thread.wait_reason == ThreadWaitReason::none && !child_thread.native_deadline.armed());
    CHECK(f.scheduler.find_thread(parent, second.value())->wait_registration.pending(second_wait.value()));
    CHECK(f.scheduler.complete_wait(second_wait.value(), WaitCompletion::timeout));
    // Re-arm the second thread, then exec from the first. Removed TIDs cannot complete.
    const auto second_again = f.wait(parent);
    CHECK(second_again.thread == second.value());
    const auto first_wait = f.wait(parent);
    CHECK(first_wait.thread == first_tid);
    CHECK(f.scheduler.find(parent)->state() == ProcessState::blocked);
    MemoryMap empty;
    CHECK(f.scheduler.replace_image(parent, f.context, empty));
    CHECK(f.scheduler.find(parent)->record_count() == 1);
    // The new leader keeps the caller's CPU until the step's put_prev.
    CHECK(
        f.scheduler.current_thread() && f.scheduler.current_thread()->tid == first_tid
        && f.scheduler.current_thread()->state == ProcessState::runnable
    );
    f.scheduler.put_prev(0);
    CHECK(!f.scheduler.current_thread());
    CHECK(!f.scheduler.complete_wait(second_again, WaitCompletion::ready));
    CHECK(!f.scheduler.complete_wait(first_wait, WaitCompletion::timeout));
    const auto after_exec = f.wait(parent);
    CHECK(after_exec.thread == first_tid && after_exec.generation > first_wait.generation);
    CHECK(!f.scheduler.complete_wait(first_wait, WaitCompletion::ready));
    CHECK(f.scheduler.complete_wait(after_exec, WaitCompletion::ready));
    // A directly cloned blocked model process must not inherit a pending wait.
    const auto parent_pending = f.wait(parent);
    const auto clone = f.scheduler.fork_process(parent);
    CHECK(clone);
    CHECK(
        f.scheduler.find_thread(parent_pending.owner, parent_pending.thread)->wait_registration.pending(parent_pending)
    );
    const auto clone_wait = f.wait(clone.value());
    CHECK(clone_wait.owner != parent_pending.owner && clone_wait.thread != parent_pending.thread);
    CHECK(f.scheduler.complete_wait(clone_wait, WaitCompletion::ready));
    CHECK(f.scheduler.complete_wait(parent_pending, WaitCompletion::ready));
}

void test_pipe_readiness_and_peer_exit()
{
    Fixture f;
    const auto reader = f.create();
    auto pipe = f.scheduler.create_pipe(f.scheduler.find(reader)->resources());
    CHECK(pipe);
    const auto pipe_id =
        f.scheduler.open_description(f.scheduler.find(reader)->fd_table().entry(pipe.value()[0])->description)->pipe;
    const auto writer_result = f.scheduler.fork_process(reader);
    CHECK(writer_result);
    const auto writer = writer_result.value();
    CHECK(f.scheduler.close_descriptor(f.scheduler.find(reader)->resources(), pipe.value()[1]));
    CHECK(f.scheduler.close_descriptor(f.scheduler.find(writer)->resources(), pipe.value()[0]));
    std::array<std::byte, 1> one{std::byte{0x37}}, out{};
    CHECK(f.scheduler.activate(reader));
    auto read = f.scheduler.read_pipe(pipe_id, out);
    CHECK(!read && read.status().code() == StatusCode::would_block);
    const auto ticket = f.scheduler.current_thread()->wait_registration.ticket();
    CHECK(f.scheduler.current_thread()->wait_registration.pending(ticket));
    f.scheduler.wake_waiters(ThreadWaitReason::pipe_write, pipe_id);
    f.scheduler.wake_waiters(ThreadWaitReason::pipe_read, pipe_id + 1);
    CHECK(f.scheduler.current_thread()->wait_registration.pending(ticket));
    CHECK(f.scheduler.activate(writer));
    CHECK(f.scheduler.write_pipe(pipe_id, one).value() == 1);
    CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::timeout));
    CHECK(f.scheduler.find_thread(ticket.owner, ticket.thread)->state == ProcessState::runnable);
    CHECK(f.scheduler.activate(reader));
    CHECK(f.scheduler.read_pipe(pipe_id, out).value() == 1 && out == one);
    CHECK(!f.scheduler.read_pipe(pipe_id, out));
    const auto eof_wait = f.scheduler.current_thread()->wait_registration.ticket();
    CHECK(f.scheduler.exit_process(writer, 0));
    CHECK(!f.scheduler.complete_wait(eof_wait, WaitCompletion::timeout));
    CHECK(f.scheduler.find_thread(eof_wait.owner, eof_wait.thread)->state == ProcessState::runnable);
    CHECK(f.scheduler.activate(reader));
    CHECK(f.scheduler.read_pipe(pipe_id, out).value() == 0);
}

void test_pipe_writer_peer_exit()
{
    Fixture f;
    const auto reader = f.create();
    auto pipe = f.scheduler.create_pipe(f.scheduler.find(reader)->resources());
    CHECK(pipe);
    const auto pipe_id =
        f.scheduler.open_description(f.scheduler.find(reader)->fd_table().entry(pipe.value()[0])->description)->pipe;
    auto writer_result = f.scheduler.fork_process(reader);
    CHECK(writer_result);
    const auto writer = writer_result.value();
    CHECK(f.scheduler.close_descriptor(f.scheduler.find(reader)->resources(), pipe.value()[1]));
    CHECK(f.scheduler.close_descriptor(f.scheduler.find(writer)->resources(), pipe.value()[0]));
    CHECK(f.scheduler.activate(writer));
    std::array<std::byte, pipe_capacity> fill{};
    CHECK(f.scheduler.write_pipe(pipe_id, fill).value() == fill.size());
    CHECK(!f.scheduler.write_pipe(pipe_id, std::span<const std::byte>{fill.data(), 1}));
    const auto wait = f.scheduler.current_thread()->wait_registration.ticket();
    CHECK(f.scheduler.current_thread()->wait_registration.pending(wait));
    CHECK(f.scheduler.exit_process(reader, 0));
    CHECK(!f.scheduler.complete_wait(wait, WaitCompletion::timeout));
    CHECK(f.scheduler.find_thread(wait.owner, wait.thread)->state == ProcessState::runnable);
    CHECK(f.scheduler.activate(writer));
    auto broken = f.scheduler.write_pipe(pipe_id, std::span<const std::byte>{fill.data(), 1});
    CHECK(!broken && broken.status().code() == StatusCode::broken_pipe);
}

void test_group_wait_membership()
{
    for (bool session : {false, true})
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto parent = f.create();
        const auto child = s.fork_process(parent);
        CHECK(child);
        const auto key = SchedulerState::child_group_wait_key(parent);
        const auto ticket = f.wait(parent, ThreadWaitReason::child, key);
        CHECK(s.set_process_group(child.value(), 0, parent));
        CHECK(s.find(parent)->leader().wait_registration.pending(ticket));
        if (session)
        {
            CHECK(s.create_session(child.value()));
        }
        else
        {
            CHECK(s.set_process_group(child.value(), 0, 0));
        }
        CHECK(!s.find(parent)->leader().wait_registration.pending(ticket));
        CHECK(s.find(child.value())->process_group_id() == child.value());
    }

    for (unsigned report = 0; report < 4; ++report)
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto parent = f.create();
        const auto peer = s.fork_process(parent);
        const auto child = s.fork_process(parent);
        const auto other = s.fork_process(parent);
        CHECK(peer && child && other && s.set_process_group(parent, peer.value(), 0));
        CHECK(s.fork_process(other.value()));
        if (report == 3)
        {
            CHECK(s.exit_process(child.value(), 12));
        }
        else if (report)
        {
            CHECK(s.stop_process(child.value(), 19));
            if (report == 2)
            {
                CHECK(s.continue_process(child.value()));
            }
        }
        const auto unrelated =
            f.wait(other.value(), ThreadWaitReason::child, SchedulerState::child_group_wait_key(parent));
        const auto next = f.wait(parent, ThreadWaitReason::child, SchedulerState::child_group_wait_key(peer.value()));
        CHECK(s.set_process_group(parent, child.value(), peer.value()));
        CHECK(s.find(parent)->leader().wait_registration.pending(next) == (report == 0));
        CHECK(s.find(other.value())->leader().wait_registration.pending(unrelated));
    }
}

void test_parent_channels()
{
    for (usize count : {1, 4, 16})
    {
        for (bool grouped : {false, true})
        {
            Fixture f;
            auto& scheduler = f.scheduler;
            const auto root = f.create();
            const auto group = scheduler.find(root)->process_group_id();
            std::array<WaitTicket, 16> waits{};
            ProcessId exiting{};
            for (usize i = 0; i < count; ++i)
            {
                CHECK(scheduler.activate(root));
                auto parent = scheduler.fork_process(root);
                CHECK(parent && scheduler.activate(parent.value()));
                auto child = scheduler.fork_process(parent.value());
                CHECK(child && scheduler.find(child.value())->process_group_id() == group);
                if (!i)
                {
                    exiting = child.value();
                }
                waits[i] = f.wait(
                    parent.value(),
                    ThreadWaitReason::child,
                    grouped ? SchedulerState::child_group_wait_key(group) : 0
                );
            }
            const auto before = scheduler.wakes(WakeSource::thread);
            CHECK(scheduler.exit_process(exiting, 23));
            const auto wakes = scheduler.wakes(WakeSource::thread) - before;
            CHECK(wakes == 1);
            for (usize i = 1; i < count; ++i)
            {
                CHECK(scheduler.find(waits[i].owner)->leader().wait_registration.pending(waits[i]));
            }
            auto status = scheduler.wait_process(waits[0].owner, exiting);
            CHECK(status && status.value() == 23);
        }
    }
}

#ifdef OK_SCHEDULER_WAIT_MODEL
namespace ok::sched
{
Scheduler* forking{};
ProcessId linking{}, adopting{}, thread_group{};

void observe_child_link(ProcessId child)
{
    if (forking)
    {
        CHECK(forking->task_table_lock().owned_by_current_cpu());
        CHECK(!forking->find(child));
        linking = child;
    }
}

void observe_state_read(ProcessId pid)
{
    CHECK(pid != adopting && pid != thread_group);
}
} // namespace ok::sched

void test_thread_group_lifecycle()
{
    Fixture f;
    auto& s = f.scheduler;
    CHECK(s.configure_cpus(2) && s.set_online_cpus(3));
    const auto pid = f.create();
    const auto peer = s.create_thread(pid, f.context);
    CHECK(peer && s.activate_thread(pid, pid, 1) && s.activate_thread(pid, peer.value(), 0));
    thread_group = pid;
    const auto child = s.create_thread(pid, f.context);
    CHECK(child);
    const auto remaining = s.exit_thread(pid, peer.value());
    CHECK(remaining && remaining.value() == 2);
    thread_group = 0;
    CHECK(s.current_tid(1) == pid && s.find_thread(pid, child.value()));
}

void test_fork_and_live_adoption()
{
    Fixture f;
    auto& s = f.scheduler;
    const arch::CpuContext context{.mode = arch::PrivilegeMode::user};
    auto init = s.create_init_process(context);
    auto parent = s.create_user_process("parent", context);
    CHECK(init && parent && s.set_runnable(init.value()) && s.set_runnable(parent.value()));
    CHECK(s.activate(parent.value()));
    forking = &s;
    auto child = s.fork_process(parent.value(), false);
    CHECK(child && !linking && !s.find(child.value()));
    CHECK(s.publish_fork(parent.value(), child.value()));
    forking = nullptr;
    CHECK(child && linking == child.value());
    auto* process = s.find(linking);
    CHECK(process && process->parent_pid() == parent.value());
    CHECK(process->process_group_id() == parent.value() && process->session_id() == parent.value());
    auto ticket = f.wait(init.value(), ThreadWaitReason::child, 0);
    adopting = linking;
    CHECK(s.exit_process(parent.value(), 0));
    adopting = 0;
    CHECK(process->parent_pid() == init.value());
    CHECK(s.find(init.value())->leader().wait_registration.pending(ticket));
    CHECK(s.exit_process(linking, 0));
    CHECK(!s.find(init.value())->leader().wait_registration.pending(ticket));
}
#endif

void test_explicit_reparent()
{
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto from = f.create(), to = f.create();
        CHECK(s.activate(from));
        const auto child = s.fork_process(from);
        CHECK(child && s.exit_process(to, 7) && s.find(to)->departed());
        const auto ticket = f.wait(from, ThreadWaitReason::child, child.value());
        CHECK(s.reparent_children(from, to).code() == StatusCode::invalid_argument);
        CHECK(s.find(from)->leader().wait_registration.pending(ticket));
        CHECK(s.find(to)->children().empty() && s.find(from)->children().size() == 1);
        CHECK(s.reap_process(to) && s.find(child.value())->parent_pid() == from);
        CHECK(s.exit_process(child.value(), 23) && !s.find(from)->leader().wait_registration.pending(ticket));
        const auto status = s.wait_process(from, child.value());
        CHECK(status && status.value() == 23);
    }
    for (bool direct : {true, false})
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto from = f.create();
        CHECK(s.activate(from));
        const auto sibling = s.fork_process(from);
        const auto child = s.fork_process(from);
        CHECK(sibling && child && s.activate(child.value()));
        const auto grandchild = s.fork_process(child.value());
        CHECK(grandchild);
        const auto to = direct ? child.value() : grandchild.value();
        const auto ticket = f.wait(from, ThreadWaitReason::child, 0);
        CHECK(s.reparent_children(from, to).code() == StatusCode::invalid_argument);
        CHECK(s.find(from)->leader().wait_registration.pending(ticket));
        CHECK(s.find(from)->children().size() == 2 && s.find(sibling.value())->parent_pid() == from);
        CHECK(s.find(child.value())->parent_pid() == from && s.find(child.value())->children().size() == 1);
        CHECK(
            s.find(grandchild.value())->parent_pid() == child.value() && s.find(grandchild.value())->children().empty()
        );
    }
    for (unsigned selector = 0; selector < 3; ++selector)
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto from = f.create(), to = f.create();
        CHECK(s.activate(from));
        const auto child = s.fork_process(from);
        CHECK(child);
        const auto pid = child.value();
        const auto key = selector == 0 ? pid : selector == 1 ? 0 : SchedulerState::child_group_wait_key(from);
        const auto old = f.wait(from, ThreadWaitReason::child, key);
        const auto next = f.wait(to, ThreadWaitReason::child, key);
        CHECK(s.reparent_children(from, to));
        CHECK(!s.find(from)->leader().wait_registration.pending(old));
        CHECK(s.wait_process(from, pid).status().code() == StatusCode::not_found);
        CHECK(s.find(to)->leader().wait_registration.pending(next));
        CHECK(s.exit_process(pid, 17));
        CHECK(!s.find(to)->leader().wait_registration.pending(next));
        const auto status = s.wait_process(to, pid);
        CHECK(status && status.value() == 17);
    }
    for (unsigned report = 0; report < 3; ++report)
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto from = f.create(), to = f.create();
        CHECK(s.activate(from));
        const auto child = s.fork_process(from);
        CHECK(child);
        if (report == 0)
        {
            CHECK(s.exit_process(child.value(), 42));
        }
        else
        {
            CHECK(s.stop_process(child.value(), 19));
            if (report == 2)
            {
                CHECK(s.continue_process(child.value()));
            }
        }
        const auto next = f.wait(to, ThreadWaitReason::child, 0);
        CHECK(s.reparent_children(from, to));
        CHECK(!s.find(to)->leader().wait_registration.pending(next));
    }
}

void test_adopted_report()
{
    Fixture f;
    auto& scheduler = f.scheduler;
    const arch::CpuContext context{.mode = arch::PrivilegeMode::user};
    auto init = scheduler.create_init_process(context);
    auto parent = scheduler.create_user_process("parent", context);
    CHECK(init && parent && scheduler.set_runnable(init.value()) && scheduler.set_runnable(parent.value()));
    CHECK(scheduler.activate(parent.value()));
    auto child = scheduler.fork_process(parent.value());
    CHECK(child && scheduler.exit_process(child.value(), 42));
    auto ticket = f.wait(init.value(), ThreadWaitReason::child, 0);
    CHECK(scheduler.exit_process(parent.value(), 0));
    CHECK(!scheduler.find(init.value())->leader().wait_registration.pending(ticket));
    auto status = scheduler.wait_process(init.value(), child.value());
    CHECK(status && status.value() == 42);
}

void test_child_exit_wake()
{
    Fixture f;
    const auto parent = f.create();
    CHECK(f.scheduler.activate(parent));
    auto child = f.scheduler.fork_process(parent);
    CHECK(child);
    auto pending = f.scheduler.wait_process(parent, child.value());
    CHECK(!pending && pending.status().code() == StatusCode::would_block);
    const auto ticket = f.scheduler.current_thread()->wait_registration.ticket();
    CHECK(f.scheduler.current_thread()->wait_registration.pending(ticket));
    CHECK(f.scheduler.exit_process(child.value(), 23));
    CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::timeout));
    CHECK(f.scheduler.find_thread(ticket.owner, ticket.thread)->state == ProcessState::runnable);
    CHECK(f.scheduler.activate(parent));
    const auto result = f.scheduler.wait_process(parent, child.value());
    CHECK(result && result.value() == 23);
    CHECK(!f.scheduler.find(child.value()));
    CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::ready));
}

void test_record_wait_owners()
{
    Fixture f;
    auto& s = f.scheduler;
    auto& boot = s.boot_resources();
    const auto* out = s.open_description(1);
    const auto key = lock_file_key(1, *out);
    RecordLock held{key, RecordLock::ofd_pid, out, 0, 9, 1};
    CHECK(s.record_lock(held, false, false) && s.flock(key, 1, 2, false));
    CHECK(s.close_descriptor(boot, 1) && !s.flock_count());
    RecordLock probe{key, 1, &boot, 0, 9, 1};
    CHECK(s.record_lock(probe, true, false) && !probe.owner);

    const auto a = f.create(), b = f.create();
    auto& owner = s.find(a)->resources();
    RecordLock classic{key, a, &owner, 10, 19, 1};
    CHECK(s.record_lock(classic, false, false));
    CHECK(s.record_lock(held, false, false));
    // An OFD wait must not complete a cycle in a classic waiter's graph.
    auto forward = held;
    forward.last = 19;
    CHECK(s.activate(b) && s.record_lock(forward, false, true).code() == StatusCode::would_block);
    const auto ticket = s.current_thread()->wait_registration.ticket();
    auto reverse = classic;
    reverse.first = 0;
    CHECK(s.activate(a) && s.record_lock(reverse, false, true).code() == StatusCode::would_block);
    CHECK(s.complete_wait(ticket, WaitCompletion::cancelled));
    held.type = 2;
    CHECK(s.record_lock(held, false, false));
    held = {key, b, &s.find(b)->resources(), 0, 9, 1};
    CHECK(s.record_lock(held, false, false));
    forward = held;
    forward.last = 19;
    CHECK(s.activate(b) && s.record_lock(forward, false, true).code() == StatusCode::would_block);
    CHECK(s.activate(a) && s.record_lock(reverse, false, true).code() == StatusCode::busy);
    CHECK(s.exit_process(b, 0));
    CHECK(s.record_lock(reverse, false, true));
    CHECK(s.exit_process(a, 0));
    CHECK(s.drain_all_resources());
}

void test_lock_admission()
{
    Fixture f;
    auto& s = f.scheduler;
    const auto owner = f.create();
    CHECK(s.activate(owner));
    auto& resources = s.find(owner)->resources();
    constexpr usize ordinary = RecordLocks::limit - RecordLocks::reserved;
    constexpr usize flocks = max_flock_entries - system_flock_entries;
    auto account = [&](ProcessId pid, u32 uid) { CHECK(s.set_credentials(pid, {.uid = uid, .euid = uid})); };
    std::array<u16, flocks + 1> ids{};
    for (usize n = 0; n < ids.size(); ++n)
    {
        auto id = s.allocate_description({.readable = true});
        CHECK(id && s.install_descriptor(resources, static_cast<i32>(n + 3), id.value()));
        ids[n] = id.value();
    }
    for (usize n = 0; n < ordinary; ++n)
    {
        const auto uid = static_cast<u32>(1000 + n / locks_per_uid);
        account(owner, uid);
        const auto first = static_cast<i64>(4 * n);
        RecordLock request{1, owner, &resources, first, first + 2, 1};
        CHECK(s.record_lock(request, false, false));
        if (n < flocks)
        {
            CHECK(s.flock(n + 1, ids[n], 2, false));
        }
        if (n + 1 == locks_per_uid)
        {
            CHECK(s.flock(n + 2, ids[n + 1], 2, false).code() == StatusCode::no_memory);
            // A different UID converting an interval does not free the
            // original charge. A failed split leaves all three bytes locked.
            account(owner, 2000);
            RecordLock conversion{1, owner, &resources, 0, 2, 0};
            CHECK(s.record_lock(conversion, false, false));
            account(owner, uid);
            RecordLock split{1, owner, &resources, 1, 1, 2};
            CHECK(s.record_lock(split, false, false).code() == StatusCode::no_memory);
            RecordLock query{1, owner + 1, &s, 1, 1, 1};
            CHECK(s.record_lock(query, true, false) && query.type == 0 && query.first == 0 && query.last == 2);
        }
    }
    account(owner, 2000);
    RecordLock extra{2, owner, &resources, 0, 1, 1};
    CHECK(s.record_lock(extra, false, false).code() == StatusCode::no_memory);
    CHECK(s.flock(100, ids.back(), 2, false).code() == StatusCode::no_memory);
    account(owner, 72);
    CHECK(s.record_lock(extra, false, false));
    CHECK(s.flock(100, ids.back(), 2, false));
    account(owner, 1000);
    CHECK(s.flock(1, ids[0], 1, false));
    CHECK(s.flock(1, ids[0], 8, false));
    RecordLock shrink{1, owner, &resources, 0, 6, 2};
    CHECK(s.record_lock(shrink, false, false));

    // Different processes with the same UID share the wait budget.
    auto park = [&](ProcessId pid)
    {
        CHECK(s.activate(pid));
        RecordLock request{2, pid, &s.find(pid)->resources(), 0, 1, 1};
        return s.record_lock(request, false, true).code();
    };
    for (usize n = 0; n < ordinary; n += max_threads_per_process)
    {
        const auto pid = f.create();
        account(pid, static_cast<u32>(1000 + n / locks_per_uid));
        for (usize i = 1; i < max_threads_per_process; ++i)
        {
            CHECK(s.create_thread(pid, f.context));
        }
        for (usize i = 0; i < max_threads_per_process; ++i)
        {
            CHECK(park(pid) == StatusCode::would_block);
        }
        if (n + max_threads_per_process == locks_per_uid)
        {
            const auto another = f.create();
            account(another, 1000);
            CHECK(park(another) == StatusCode::no_memory);
        }
    }
    const auto last = f.create();
    account(last, 2000);
    CHECK(park(last) == StatusCode::no_memory);
    account(last, 72);
    CHECK(park(last) == StatusCode::would_block);
    extra.type = 2;
    CHECK(s.record_lock(extra, false, false));
    CHECK(s.drain_all_resources());
}

void test_finite_wait_capacity()
{
    Fixture f;
    constexpr usize capacity = max_processes * max_threads_per_process;
    std::array<WaitTicket, capacity> tickets{};
    usize count = 0;
    for (usize process = 0; process < max_processes; ++process)
    {
        const auto pid = f.create();
        for (usize thread = 1; thread < max_threads_per_process; ++thread)
        {
            CHECK(f.scheduler.create_thread(pid, f.context));
        }
        CHECK(!f.scheduler.create_thread(pid, f.context));
        for (usize thread = 0; thread < max_threads_per_process; ++thread)
        {
            tickets[count] = f.wait(pid, ThreadWaitReason::pipe_read, 101);
            for (usize old = count - thread; old < count; ++old)
            {
                CHECK(tickets[old].thread != tickets[count].thread);
            }
            ++count;
        }
        CHECK(f.scheduler.find(pid)->state() == ProcessState::blocked);
    }
    CHECK(count == capacity && f.scheduler.process_count() == max_processes);
    CHECK(!f.scheduler.create_process("overflow", f.context));
    CHECK(!f.scheduler.schedule_next());
    CHECK(f.scheduler.wait_channels().linked(static_cast<u8>(ThreadWaitReason::pipe_read), 101) == capacity);
    CHECK(!f.scheduler.unqueued_waits() && f.scheduler.earliest_deadline() == DeadlineHeap<deadline_keys>::never);
    f.scheduler.wake_waiters(ThreadWaitReason::pipe_read, 101);
    CHECK(f.scheduler.wait_channels().linked(static_cast<u8>(ThreadWaitReason::pipe_read), 101) == 0);
    CHECK(f.scheduler.earliest_deadline() == DeadlineHeap<deadline_keys>::never);
    for (const auto& ticket : tickets)
    {
        auto* thread = f.scheduler.find_thread(ticket.owner, ticket.thread);
        CHECK(thread && thread->state == ProcessState::runnable);
        CHECK(!thread->wait_registration.pending(ticket));
        CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::timeout));
    }
    CHECK(f.scheduler.schedule_next());
}

void test_signal_termination_range()
{
    Fixture f;
    const auto parent = f.create();
    for (unsigned signal = 1; signal <= 128; ++signal)
    {
        CHECK(f.scheduler.activate(parent));
        const auto child = f.scheduler.fork_process(parent);
        CHECK(child);
        const auto ticket = f.wait(parent, ThreadWaitReason::child, child.value());
        CHECK(f.scheduler.terminate_process(child.value(), static_cast<u8>(signal)));
        const auto* dead = f.scheduler.find(child.value());
        CHECK(dead && dead->state() == ProcessState::zombie);
        // Preserve the raw Linux-compatible word; 128 aliases the core bit.
        CHECK(dead->wait_status() == static_cast<i32>(signal));
        CHECK(dead->leader().state == ProcessState::exited);
        CHECK(!f.scheduler.complete_wait(ticket, WaitCompletion::timeout));
        CHECK(f.scheduler.find(parent)->leader().state == ProcessState::runnable);
        CHECK(!f.scheduler.terminate_process(child.value(), static_cast<u8>(signal)));
        CHECK(f.scheduler.wait_process(parent, child.value()));
        CHECK(!f.scheduler.find(child.value()));
    }
    for (const u8 signal : {u8{0}, u8{129}, u8{255}})
    {
        const auto child = f.scheduler.fork_process(parent);
        CHECK(child);
        CHECK(!f.scheduler.terminate_process(child.value(), signal));
        CHECK(f.scheduler.find(child.value())->state() == ProcessState::runnable);
        CHECK(f.scheduler.exit_process(child.value(), 7));
        CHECK(f.scheduler.wait_process(parent, child.value()));
    }
}

// The queue path (smp-scaling WP4a, spec 4.1 and 4.2) on one model CPU
// and on two: transitions queue user threads, pick validates entries, and
// the process state follows its threads.
struct QueueFixture
{
    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};

    explicit QueueFixture(usize cpus = 1)
    {
        CHECK(scheduler.configure_cpus(cpus));
        CHECK(scheduler.set_online_cpus((1u << cpus) - 1));
    }

    ProcessId user()
    {
        auto pid = scheduler.create_user_process("queued-user", context);
        CHECK(pid);
        scheduler.find_thread(pid.value(), pid.value())->native_active = true;
        CHECK(scheduler.set_runnable(pid.value()));
        return pid.value();
    }

    ThreadControlBlock& thread(ProcessId pid, ThreadId tid = 0)
    {
        return *scheduler.find_thread(pid, tid ? tid : pid);
    }

    // Picks on `cpu` and checks the identity.
    void run(ProcessId pid, ThreadId tid = 0, smp::CpuId cpu = 0)
    {
        const auto picked = scheduler.pick(cpu);
        CHECK(picked && picked->ref == (ThreadRef{pid, tid ? tid : pid}) && !picked->probed);
        CHECK(thread(pid, tid).state == ProcessState::running && thread(pid, tid).on_cpu == cpu);
    }
};

// Cross each publication from the reader side. A writer cannot read its own odd sequence.
void test_cpu_stats_publication()
{
    QueueFixture f{2};
    const auto pid = f.user();
    auto& scheduler = f.scheduler;
    scheduler.set_accounting_clock([]() noexcept -> u64 { return 1; });
    const auto sample_across = [&](auto change)
    {
        const smp::ScopedHostedCpu reader{1};
        unsigned reads = 0;
        const auto result = scheduler.cpu_slot(0).times.observe(
            [&](CpuTimes::Sample sample)
            {
                if (++reads == 1)
                {
                    CHECK(
                        scheduler.current_pid(0) == sample.current.pid && scheduler.current_tid(0) == sample.current.tid
                    );
                    const smp::ScopedHostedCpu writer{0};
                    change();
                }
                return sample;
            }
        );
        const auto stats = scheduler.cpu_stats(0);
        CHECK(reads == 2 && stats.dispatches == result.dispatches);
        CHECK(stats.current_pid == result.current.pid && stats.current_tid == result.current.tid);
        CHECK(scheduler.current_pid(0) == stats.current_pid && scheduler.current_tid(0) == stats.current_tid);
        return stats;
    };
    const auto running = sample_across([&] { f.run(pid); });
    CHECK(running.dispatches == 1 && running.current_pid == pid && running.current_tid == pid);
    CHECK(scheduler.activate_thread(pid, pid));
    const auto idle = sample_across([&] { scheduler.put_prev(0); });
    CHECK(idle.dispatches == 2 && !idle.current_pid && !idle.current_tid);
}

void test_queue_path_transitions()
{
    QueueFixture f;
    const auto pid = f.user();
    // Created and made runnable: queued on the only CPU.
    CHECK(f.thread(pid).queued_cpu == 0 && f.scheduler.run_queue(0).size() == 1);
    CHECK(f.scheduler.find(pid)->state() == ProcessState::runnable);
    f.run(pid);
    CHECK(f.scheduler.find(pid)->state() == ProcessState::running && f.scheduler.run_queue(0).empty());
    // Armed, then completed while still on the CPU: put_prev queues it.
    auto ticket = f.scheduler.register_current_wait(ThreadWaitReason::poll, 3);
    CHECK(ticket && f.scheduler.find(pid)->state() == ProcessState::blocked);
    CHECK(f.scheduler.complete_wait(ticket.value(), WaitCompletion::ready));
    CHECK(f.thread(pid).queued_cpu == no_cpu && f.thread(pid).on_cpu == 0);
    CHECK(f.scheduler.find(pid)->state() == ProcessState::runnable);
    f.scheduler.put_prev(0);
    CHECK(f.thread(pid).queued_cpu == 0 && f.thread(pid).on_cpu == no_cpu);
    CHECK(f.thread(pid).state == ProcessState::runnable && !f.scheduler.cpu_slot(0).occupied());
    // Parked, then completed: the completion queues it.
    f.run(pid);
    ticket = f.scheduler.register_current_wait(ThreadWaitReason::poll, 4);
    CHECK(ticket);
    f.scheduler.put_prev(0);
    CHECK(f.thread(pid).queued_cpu == no_cpu && f.scheduler.run_queue(0).empty());
    CHECK(f.scheduler.find(pid)->state() == ProcessState::blocked);
    CHECK(f.scheduler.complete_wait(ticket.value(), WaitCompletion::timeout));
    CHECK(f.thread(pid).queued_cpu == 0 && f.scheduler.run_queue(0).size() == 1);
    CHECK(f.scheduler.wakes(WakeSource::timer) == 1 && f.scheduler.wakes(WakeSource::thread) == 1);
    // A clone is queued at creation, after the queued leader (FIFO).
    auto sibling = f.scheduler.create_thread_prepared(
        pid,
        f.context,
        [](ThreadControlBlock& created)
        {
            created.native_active = true;
            return Status::success();
        }
    );
    CHECK(sibling && f.thread(pid, sibling.value()).queued_cpu == 0 && f.scheduler.run_queue(0).size() == 2);
    f.run(pid);
    f.scheduler.put_prev(0);
    f.run(pid, sibling.value());
    f.scheduler.put_prev(0);
    f.run(pid);
    f.scheduler.put_prev(0);
    // A stopped process's entries are dropped at pick; continue queues them again.
    CHECK(f.scheduler.stop_process(pid, 19));
    CHECK(!f.scheduler.pick(0) && f.scheduler.run_queue(0).empty());
    CHECK(f.thread(pid).queued_cpu == no_cpu && f.thread(pid, sibling.value()).queued_cpu == no_cpu);
    CHECK(f.scheduler.continue_process(pid));
    CHECK(f.scheduler.run_queue(0).size() == 2);
    // A parked thread whose wait a signal would interrupt: probed, picked
    // blocked, and runnable only once its resume completes the wait.
    f.run(pid);
    ticket = f.scheduler.register_current_wait(ThreadWaitReason::pipe_read, 5);
    CHECK(ticket);
    f.scheduler.put_prev(0);
    CHECK(f.scheduler.probe_wait(ticket.value()));
    CHECK(!f.scheduler.probe_wait(ticket.value()));
    f.run(pid, sibling.value());
    f.scheduler.put_prev(0);
    const auto probed = f.scheduler.pick(0);
    CHECK(probed && probed->ref == (ThreadRef{pid, pid}) && probed->probed);
    CHECK(f.thread(pid).state == ProcessState::blocked && f.thread(pid).probe && f.thread(pid).on_cpu == 0);
    f.scheduler.begin_probe(0);
    CHECK(!f.thread(pid).probe);
    CHECK(!f.scheduler.resume_current(0));
    CHECK(f.scheduler.complete_wait(ticket.value(), WaitCompletion::interrupted));
    CHECK(f.scheduler.resume_current(0) && f.thread(pid).state == ProcessState::running);
    f.scheduler.put_prev(0);
    // A kernel_thread record is never queued by a transition.
    auto kernel = f.scheduler.create_process("kernel-record", f.context);
    CHECK(kernel && f.scheduler.set_runnable(kernel.value()));
    CHECK(f.thread(kernel.value()).queued_cpu == no_cpu);
    // Nothing for the audit to repair; an orphaned runnable thread is repaired once.
    CHECK(f.scheduler.audit_queues() == 0);
    // A missed enqueue (the leader made runnable behind the scheduler's back)
    // and a blocked thread without a pending wait: one repair each.
    CHECK(f.scheduler.block_process(pid) && f.scheduler.run_queue(0).empty());
    f.thread(pid).state = ProcessState::runnable;
    const auto repairs = smp::check_total(smp::KernelCheck::audit_repairs);
    CHECK(f.scheduler.audit_queues() == 2 && f.thread(pid).queued_cpu == 0);
    CHECK(
        f.thread(pid, sibling.value()).state == ProcessState::runnable && f.thread(pid, sibling.value()).queued_cpu == 0
    );
    CHECK(smp::check_total(smp::KernelCheck::audit_repairs) == repairs + 2 && f.scheduler.audit_queues() == 0);
    CHECK(smp::check_total(smp::KernelCheck::queue) == 0 && smp::check_total(smp::KernelCheck::pin) == 0);
}

void test_queue_path_two_cpus()
{
    QueueFixture f{2};
    const auto pid = f.user();
    CHECK(f.thread(pid).queued_cpu == 0);
    // CPU 1 steals from CPU 0's queue; the CPU slot pins the process.
    {
        const smp::ScopedHostedCpu cpu{1};
        f.run(pid, 0, 1);
        CHECK(f.scheduler.cpu_slot(1).occupied() && f.scheduler.pin(pid));
        f.scheduler.put_prev(1);
    }
    CHECK(f.thread(pid).queued_cpu == 1 && f.thread(pid).last_cpu == 1);
    // An offline CPU's queue is closed and its entries move.
    CHECK(f.scheduler.offline_cpu(1));
    CHECK(f.scheduler.run_queue(1).closed() && f.thread(pid).queued_cpu == 0);
    CHECK(f.scheduler.online_cpu(1) && !f.scheduler.run_queue(1).closed());
    // An entry the affinity no longer admits is queued again where it may run.
    CHECK(f.scheduler.set_thread_affinity(*f.scheduler.find(pid), f.thread(pid), 1u << 1));
    CHECK(!f.scheduler.pick(0) && f.thread(pid).queued_cpu == 1);
    // The idle handshake: an empty system halts; the waker's push wakes it.
    // Without concurrent locks (a UP build) only the own queue counts and no
    // CPU is ever woken by another.
    constexpr bool concurrent = smp::concurrent_locks;
    CHECK(
        f.scheduler.enter_idle(0)
        == (concurrent ? SchedulerState::IdleCheck::steal_hint : SchedulerState::IdleCheck::halt)
    );
    {
        const smp::ScopedHostedCpu cpu{1};
        f.run(pid, 0, 1);
        auto ticket = f.scheduler.register_current_wait(ThreadWaitReason::poll, 9);
        CHECK(ticket);
        f.scheduler.put_prev(1);
        CHECK(f.scheduler.enter_idle(1) == SchedulerState::IdleCheck::halt && f.scheduler.cpu_idle(1));
        CHECK(!f.scheduler.take_wake_request(1));
        {
            const smp::ScopedHostedCpu waker{0};
            CHECK(f.scheduler.complete_wait(ticket.value(), WaitCompletion::ready));
        }
        CHECK(f.scheduler.take_wake_request(1) == concurrent && !f.scheduler.take_wake_request(1));
        CHECK(f.scheduler.enter_idle(1) == SchedulerState::IdleCheck::own_work && !f.scheduler.cpu_idle(1));
        f.run(pid, 0, 1);
        f.scheduler.put_prev(1);
    }
    // A reaped process keeps its slot while a pin holds it; the CPU slot's
    // own pin went with the exit's put_prev of CPU 1.
    {
        const smp::ScopedHostedCpu cpu{1};
        f.run(pid, 0, 1);
    }
    auto held = f.scheduler.pin(pid);
    CHECK(held && f.scheduler.exit_process(pid, 0).code() == StatusCode::busy);
    CHECK(f.scheduler.cpu_slot(1).occupied() && !f.scheduler.frozen(pid));
    {
        const smp::ScopedHostedCpu cpu{1};
        CHECK(f.scheduler.exit_process(pid, 0) && !f.scheduler.cpu_slot(1).occupied());
    }
    CHECK(f.scheduler.reap_process(pid) && !f.scheduler.find(pid) && f.scheduler.slot_of(pid));
    held.release();
    CHECK(!f.scheduler.slot_of(pid));
    CHECK(smp::check_total(smp::KernelCheck::queue) == 0 && smp::check_total(smp::KernelCheck::pin) == 0);
}

// Exec from a sibling while the leader is parked, or after it exited: the
// leader takes the worker's CPU slot, including the running slice.
void test_queue_path_exec_from_sibling()
{
    QueueFixture f;
    static u64 clock = 1;
    f.scheduler.set_accounting_clock([]() noexcept { return clock; });
    const auto user = arch::configured_arch_operations().make_user_context({0x40'0000, 0x80'0000});
    const auto repairs = smp::check_total(smp::KernelCheck::audit_repairs);
    for (const bool leader_exited : {false, true})
    {
        const auto pid = f.user();
        auto sibling = f.scheduler.create_thread_prepared(
            pid,
            f.context,
            [](ThreadControlBlock& created)
            {
                created.native_active = true;
                return Status::success();
            }
        );
        CHECK(sibling);
        f.run(pid);
        clock += 17;
        if (leader_exited)
        {
            CHECK(f.scheduler.exit_thread(pid, pid, 0));
        }
        else
        {
            CHECK(f.scheduler.register_current_wait(ThreadWaitReason::futex, 6));
            f.scheduler.put_prev(0);
        }
        CHECK(f.thread(pid).on_cpu == no_cpu && f.thread(pid).queued_cpu == no_cpu);
        f.run(pid, sibling.value());
        auto& process = *f.scheduler.find(pid);
        f.scheduler.account_user_mode(sched::SchedulerState::UserEntry::begin);
        clock += 45;
        f.scheduler.account_user_mode(sched::SchedulerState::UserEntry::trapped);
        clock += 52;
        f.scheduler.put_prev(0);
        f.run(pid, sibling.value());
        clock += 40;
        const auto before = f.scheduler.process_cpu_ns(process);
        CHECK(before == 154);
        const auto worker = f.scheduler.cpu_stats(0);
        CHECK(worker.current_pid == pid && worker.current_tid == sibling.value());
        CHECK(f.scheduler.replace_image(pid, user, {}));
        const auto leader = f.scheduler.cpu_stats(0);
        CHECK(leader.current_pid == pid && leader.current_tid == pid && leader.dispatches == worker.dispatches);
        const auto usage = f.scheduler.cpu_usage(process, 1);
        CHECK(usage.user == 45 && usage.system == 92);
        CHECK(f.scheduler.process_cpu_ns(process) == before);
        // The leader takes the caller's CPU slot; the step's put_prev queues
        // it, so no lock-free pick elsewhere starts it while exec finishes.
        CHECK(f.scheduler.find(pid)->record_count() == 1 && f.scheduler.cpu_slot(0).occupied());
        CHECK(f.scheduler.current_tid(0) == pid && f.thread(pid).on_cpu == 0);
        CHECK(f.thread(pid).state == ProcessState::runnable && f.thread(pid).queued_cpu == no_cpu);
        CHECK(f.scheduler.run_queue(0).size() == 0 && f.scheduler.audit_queues() == 0);
        f.scheduler.put_prev(0);
        CHECK(!f.scheduler.cpu_slot(0).occupied() && f.thread(pid).on_cpu == no_cpu);
        CHECK(f.thread(pid).state == ProcessState::runnable && f.thread(pid).queued_cpu == 0);
        CHECK(f.scheduler.run_queue(0).size() == 1 && f.scheduler.audit_queues() == 0);
        // The loader's install gives the new image its native context.
        f.thread(pid).native_active = true;
        f.run(pid);
        CHECK(f.scheduler.process_cpu_ns(process) == before);
        CHECK(f.scheduler.cpu_usage(process, 1).system == 92);
        f.scheduler.put_prev(0);
        CHECK(f.scheduler.exit_process(pid, 0) && f.scheduler.reap_process(pid));
    }
    CHECK(smp::check_total(smp::KernelCheck::queue) == 0 && smp::check_total(smp::KernelCheck::pin) == 0);
    CHECK(smp::check_total(smp::KernelCheck::audit_repairs) == repairs);
}

void test_exiting_slice()
{
    Fixture f;
    static u64 now = 10;
    f.scheduler.set_accounting_clock([]() noexcept { return now; });
    const auto pid = f.create();
    CHECK(f.scheduler.activate(pid));
    auto& process = *f.scheduler.find(pid);
    now = 100;
    CHECK(f.scheduler.process_cpu_ns(process) == 90);
    // Between exit_thread's task unlock and vacate_cpu_slot.
    process.leader().slot_state = ThreadSlotState::exited;
    CHECK(f.scheduler.process_cpu_ns(process) == 90);
    f.scheduler.put_prev(0);
    CHECK(f.scheduler.process_cpu_ns(process) == 90);
}

usize visits(auto indices)
{
    usize count = 0;
    for ([[maybe_unused]] auto i : indices)
    {
        ++count;
    }
    return count;
}

usize visits(const FileDescriptorTable& files)
{
    usize count = 0;
    files.visit([&](i32, const FileDescriptor&) { ++count; });
    return count;
}

void test_resource_visits()
{
    for (usize n : {3, 16, 64})
    {
        Fixture f;
        auto& s = f.scheduler;
        const auto pid = f.create();
        auto& r = s.find(pid)->resources();
        for (usize i = 3; i < n; ++i)
        {
            CHECK(s.install_descriptor(r, i, 1));
        }
        CHECK(r.files.open_count() == n && visits(r.files) == n);
        auto* open = s.open_description(1);
        const auto refs = open->references;
        const auto closed = s.resource_drain_report().descriptors_consumed;
        if (n > 3)
        {
            open->references = ~usize{0} - 1;
            const auto failed = s.fork_process(pid);
            CHECK(!failed && failed.status().code() == StatusCode::overflow);
            CHECK(open->references == ~usize{0} - 1 && s.created_processes() == 1);
            CHECK(visits(s.processes().indices()) == 1 && s.find(pid)->children().empty());
            open->references = refs;
        }
        const auto child = s.fork_process(pid);
        CHECK(child && open->references == refs + n - 2);
        // Discarding the embryo drains its record, but no descriptor of it.
        CHECK(s.resource_drain_report().descriptors_consumed == closed && !s.resource_drain_report().failed_releases);
        CHECK(visits(s.processes().indices()) == 2);
        auto& copy = s.find(child.value())->resources();
        CHECK(visits(copy.files) == n);
        CHECK(s.close_on_exec_descriptors(copy));
        CHECK(s.exit_process(child.value(), 0));
        CHECK(visits(copy.files) == 0);
        CHECK(s.wait_process(pid, child.value()) && open->references == refs);
        CHECK(!s.slot_of(child.value()) && visits(s.processes().indices()) == 1);
    }
}

void test_sparse_slots()
{
    Fixture f;
    auto& s = f.scheduler;
    for (usize i = 1; i < max_processes; ++i)
    {
        const auto old = f.create();
        CHECK(s.exit_process(old, 0) && s.reap_process(old));
    }
    const auto pid = f.create();
    CHECK(s.slot_of(pid) == max_processes - 1 && visits(s.processes().indices()) == 1);
    RoundRobinPolicy policy;
    const auto pick = policy.pick_next(s.processes(), pid, 0);
    CHECK(pick && pick.value() == pid);
    auto& r = s.find(pid)->resources();
    static_assert(std::is_same_v<decltype(r.files.entry(63)), const FileDescriptor*>);
    auto slot = s.reserve_descriptor_slot(r, 63);
    CHECK(slot && slot.value().fd == 63);
    CHECK(!r.files.set_close_on_exec(63, true));
    CHECK(visits(r.files) == 3 && r.files.contains(63) && r.files.open_count() == 3);
    // The reservation stays with the parent. The child gets neither it nor its mask bit.
    const auto early = s.fork_process(pid);
    CHECK(early);
    auto& fresh = s.find(early.value())->resources();
    CHECK(
        visits(fresh.files) == 3 && fresh.files.open_count() == 3 && !fresh.files.contains(63)
        && !fresh.files.has_reservations()
    );
    CHECK(visits(r.files) == 3 && r.files.contains(63) && r.files.entry(63)->reservation);
    CHECK(s.exit_process(early.value(), 0) && s.wait_process(pid, early.value()));
    s.cancel_descriptor_slot(r, slot.value());
    CHECK(visits(r.files) == 3 && !r.files.contains(63));
    CHECK(s.install_descriptor(r, 63, 1, false));
    CHECK(r.files.set_close_on_exec(63, true) && r.files.entry(63)->close_on_exec);
    const auto child = s.fork_process(pid);
    CHECK(child && visits(s.processes().indices()) == 2);
    auto& copy = s.find(child.value())->resources();
    CHECK(copy.files.contains(63) && s.close_on_exec_descriptors(copy));
    CHECK(!copy.files.contains(63) && r.files.contains(63) && visits(copy.files) == 3);
    auto held = s.pin(child.value());
    CHECK(held && s.exit_process(child.value(), 0) && s.wait_process(pid, child.value()));
    CHECK(s.process_count() == 1 && visits(s.processes().indices()) == 2);
    held.release();
    CHECK(visits(s.processes().indices()) == 1 && s.find(pid));
}

void test_model_teardown()
{
    constexpr usize pages = 128;
    alignas(4096) static std::array<std::byte, pages * 4096> ram;
    static memory::FrameMetadataStorage<pages> metadata;
    memory::FrameAllocator frames;
    const memory::MemoryRegion region{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    tests::task_frames = &frames;
    for (bool early : {false, true})
    {
        Fixture fixture;
        auto& scheduler = fixture.scheduler;
        const auto run = [&]
        {
            const auto bound = tests::give_task_frames(scheduler);
            CHECK(bound);
            CHECK(scheduler.configure_cpus(4));
            for (usize i = 0; i < 4; ++i)
            {
                fixture.create();
            }
            for (smp::CpuId cpu = 0; cpu < 4; ++cpu)
            {
                CHECK(scheduler.schedule_next_on_cpu(cpu));
                if (early && cpu == 1)
                {
                    return;
                }
            }
            CHECK(frames.free_frames() < pages);
        };
        run();
        CHECK(frames.free_frames() == pages && !scheduler.process_count());
        for (smp::CpuId cpu = 0; cpu < 4; ++cpu)
        {
            CHECK(!scheduler.current_pid(cpu));
        }
    }
    tests::task_frames = nullptr;
}

void test_pty_field()
{
    using Op = ConsoleControlOperation;
    Fixture f;
    auto& s = f.scheduler;
    const auto pid = f.create();
    CHECK(s.activate(pid));
    auto& owner = *s.find(pid);
    owner.set_execution(ProcessExecution::user_process);
    owner.leader().native_active = true;
    auto& resources = owner.resources();
    auto pair = s.prepare_pty_pair(pid, 0);
    CHECK(pair && pair.value().validate());
    const auto fds = pair.value().descriptors();
    pair.value().publish_checked();
    const auto master = resources.files.entry(fds[0])->description;
    const auto slave = resources.files.entry(fds[1])->description;
    const auto subject = s.terminal_subject(slave).value();
    const auto endpoint = s.open_description(master)->pty_endpoint;
    static u64 revoked{}, woken{};
    static SchedulerState* current{};
    current = &s;
    const auto bind = [&](u64 generation)
    {
        const TtyLock::Guard tty(s.tty_lock());
        return s.watch_pty(
                   endpoint,
                   generation,
                   [](u64 old) -> PtyField::Wake
                   {
                       CHECK(current->tty_lock().owned_by_current_cpu());
                       revoked = old;
                       return []
                       {
                           CHECK(!current->tty_lock().owned_by_current_cpu());
                           ++woken;
                       };
                   }
               )
               != nullptr;
    };
    constexpr u32 hidden = tty::lflag::icanon, line = hidden | tty::lflag::echo, drawn = 0;
    const auto read_as = [&](u32 flags)
    {
        auto mode = tty::raw_pair_termios();
        mode.lflag |= flags;
        CHECK(s.terminal_control(subject, {.operation = Op::set_now, .termios = mode}));
    };
    const auto group = [&](ProcessId id)
    { CHECK(s.terminal_control(subject, {.operation = Op::set_foreground, .scalar = static_cast<i32>(id)})); };
    CHECK(!bind(1));
    read_as(line);
    CHECK(s.terminal_control(subject, {.operation = Op::acquire}) && bind(1));
    group(pid);
    read_as(line);
    CHECK(!revoked);
    read_as(hidden);
    CHECK(revoked == 1 && woken == 1 && !bind(2));
    read_as(drawn);
    CHECK(bind(2));
    const auto child = s.fork_process(pid).value();
    CHECK(s.set_process_group(pid, child, child) && revoked == 1);
    group(child);
    CHECK(revoked == 2 && bind(3));
    // A stopped group keeps its terminal until somebody else takes it.
    CHECK(s.stop_process(child, 19) && revoked == 2 && bind(3));
    CHECK(s.continue_process(child) && revoked == 2);
    const auto other = s.fork_process(pid).value();
    CHECK(s.set_process_group(pid, other, child));
    CHECK(s.exit_process(child, 0) && revoked == 2);
    CHECK(s.create_session(other) && revoked == 3 && !bind(4));
    // A retained zombie can reserve a number but cannot receive text.
    group(child);
    CHECK(!bind(4));
    const auto moved = s.fork_process(pid).value();
    CHECK(s.set_process_group(pid, moved, child) && bind(4));
    CHECK(s.set_process_group(pid, moved, pid) && revoked == 4 && !bind(5));
    CHECK(s.set_process_group(pid, moved, child) && bind(5));
    CHECK(s.exit_thread(moved, s.find(moved)->leader().tid).value() == 0 && revoked == 5 && !bind(6));
    group(pid);
    CHECK(bind(6));
    CHECK(s.terminal_control(subject, {.operation = Op::detach}) && revoked == 6 && !bind(7));
    CHECK(s.terminal_control(subject, {.operation = Op::acquire}) && bind(7));
    const auto last = s.fork_process(pid).value();
    CHECK(s.set_process_group(pid, last, last));
    group(last);
    CHECK(revoked == 7 && bind(8));
    CHECK(s.exit_process(last, 0) && revoked == 8 && !bind(9));
    group(pid);
    CHECK(bind(9));
    CHECK(s.exit_process(moved, 0) && s.exit_process(other, 0));
    CHECK(s.close_descriptor(resources, fds[1]) && revoked == 9 && woken == 9 && !bind(10));
    CHECK(s.close_descriptor(resources, fds[0]) && !bind(10));
    CHECK(s.drain_all_resources());
}

int main()
{
    test_model_teardown();
    test_pty_field();
    test_resource_visits();
    test_sparse_slots();
    test_exiting_slice();
    test_record_wait_owners();
    test_lock_admission();
    test_cpu_stats_publication();
    test_queue_path_transitions();
    test_queue_path_two_cpus();
    test_queue_path_exec_from_sibling();
    test_signal_termination_range();
    test_identity_rearm_and_completion_order();
    test_identity_retirement();
    test_stable_slots_and_lifecycle();
    test_current_thread_exec_and_fork();
    test_pipe_readiness_and_peer_exit();
    test_pipe_writer_peer_exit();
    test_parent_channels();
    test_group_wait_membership();
#ifdef OK_SCHEDULER_WAIT_MODEL
    test_thread_group_lifecycle();
    test_fork_and_live_adoption();
#endif
    test_explicit_reparent();
    test_adopted_report();
    test_child_exit_wake();
    test_finite_wait_capacity();
    std::printf("PASS scheduler wait integration checks=%zu guest=0 smp=0\n", checks);
}
