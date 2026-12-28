#include "ok/sched/scheduler.hpp"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
using namespace ok;
using namespace ok::sched;
static usize checks;
#define CHECK(x)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        if (!(x))                                                                                                      \
        {                                                                                                              \
            std::fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                            \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

namespace ok::sched
{
struct SchedulerIdentityTestAccess
{
    static void exhaust_after_one(SchedulerState& scheduler)
    {
        scheduler.next_task_id_ = max_task_id;
    }
};
} // namespace ok::sched

struct Fixture
{
    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};

    ProcessId process()
    {
        auto p = scheduler.create_process("threads", context);
        CHECK(p);
        CHECK(scheduler.set_runnable(p.value()));
        CHECK(scheduler.find(p.value())->leader().tid == p.value());
        return p.value();
    }

    ThreadId peer(ProcessId pid)
    {
        auto p = scheduler.create_thread(pid, context);
        CHECK(p);
        return p.value();
    }
};

void charged_process_lifetime()
{
    constexpr usize pages = (((sizeof(ProcessControlBlock) + 63) & ~usize{63}) + 64 + 4095) / 4096;
    alignas(4096) static std::array<std::byte, (pages + 1) * 4096> ram;
    static memory::FrameMetadataStorage<pages + 1> metadata;
    const memory::MemoryRegion map{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
    memory::FrameAllocator frames;
    CHECK(frames.initialize({&map, 1}, 4096, metadata.bytes));
    Fixture f;
    CHECK(f.scheduler.bind_process_frames(frames, pages + 1, 1));
    static memory::OwnerColumn<u32, max_processes> field;
    field.bind(f.scheduler.process_fields());
    f.scheduler.set_process_fields(
        [](uptr base, usize) -> Status
        {
            field.construct(base);
            return Status::no_memory("refused auxiliary storage");
        }
    );
    CHECK(!f.scheduler.create_process("rollback", f.context) && frames.free_frames() == pages + 1);
    f.scheduler.set_process_fields(
        [](uptr base, usize) -> Status
        {
            field.construct(base);
            return {};
        }
    );
    const auto pid = f.process();
    auto pin = f.scheduler.pin(pid);
    const auto slot = pin->process_slot();
    CHECK(field.present(slot) && !field[slot]);
    field[slot] = 42;
    CHECK(pin && frames.free_frames() == 1);
    CHECK(f.scheduler.exit_process(pid, 0) && f.scheduler.reap_process(pid));
    const auto refused = f.scheduler.create_process("blocked", f.context);
    CHECK(!refused && refused.status().code() == StatusCode::no_memory);
    CHECK(!f.scheduler.process_count() && frames.free_frames() == 1 && pin->pid() == pid);
    CHECK(field[slot] == 42);
    pin.release();
    CHECK(!field.present(slot) && frames.free_frames() == pages + 1);
    auto next = f.process();
    CHECK(next != pid && f.scheduler.exit_process(next, 0) && f.scheduler.reap_process(next));
    CHECK(frames.free_frames() == pages + 1);
}

// A process pays for more TCBs with its ninth thread, keeps them through exec
// and gives them back when it is reaped.
void thread_banks()
{
    constexpr usize block = (((sizeof(ProcessControlBlock) + 63) & ~usize{63}) + 64 + 4095) / 4096;
    constexpr usize bank = (thread_bank_slots * sizeof(ThreadControlBlock) + 4095) / 4096;
    constexpr usize pages = block + 2 * bank + 1;
    alignas(4096) static std::array<std::byte, pages * 4096> ram;
    static memory::FrameMetadataStorage<pages> metadata;
    const memory::MemoryRegion map{reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable};
    memory::FrameAllocator frames;
    CHECK(frames.initialize({&map, 1}, 4096, metadata.bytes));
    Fixture f;
    CHECK(f.scheduler.bind_process_frames(frames, pages, 1));
    const auto pid = f.process();
    auto* process = f.scheduler.find(pid);
    const auto alone = frames.free_frames();
    std::array<ThreadId, 3 * thread_bank_slots> tids{pid};
    std::array<ThreadControlBlock*, tids.size()> tcbs{&process->leader()};
    for (usize i = 1; i < tids.size(); ++i)
    {
        CHECK(process->thread_slots() == (i + thread_bank_slots - 1) / thread_bank_slots * thread_bank_slots);
        tids[i] = f.peer(pid);
        tcbs[i] = f.scheduler.find_thread(pid, tids[i]);
        CHECK(tcbs[i] && tcbs[i] == &process->thread_slot(i) && process->slot_of(*tcbs[i]) == i);
        CHECK(f.scheduler.find_thread_by_tid(tids[i]) == tcbs[i]);
        CHECK(frames.free_frames() == alone - i / thread_bank_slots * bank);
    }
    const ThreadControlBlock foreign{};
    CHECK(process->slot_of(foreign) == max_threads_per_process);
    // Without memory for the fourth bank the caller may try again later.
    const auto refused = f.scheduler.create_thread(pid, f.context);
    CHECK(!refused && refused.status().code() == StatusCode::would_block);
    usize seen = 0;
    for (auto& thread : process->live_threads())
    {
        CHECK(&thread == tcbs[seen] && thread.tid == tids[seen]);
        ++seen;
    }
    CHECK(seen == tids.size() && process->live_count() == seen);
    // A thread of the last bank runs, and its record is reused in place.
    CHECK(f.scheduler.activate_thread(pid, tids.back()) && f.scheduler.current_tid(0) == tids.back());
    CHECK(f.scheduler.exit_thread(pid, tids.back()).value() == tids.size() - 1);
    const auto fresh = f.peer(pid);
    CHECK(f.scheduler.find_thread(pid, fresh) == tcbs.back());
    CHECK(f.scheduler.replace_image(pid, f.context, {}));
    CHECK(process->record_count() == 1 && process->thread_slots() == tids.size());
    CHECK(f.scheduler.find_thread(pid, f.peer(pid)) == tcbs[1] && frames.free_frames() == alone - 2 * bank);
    CHECK(f.scheduler.exit_process(pid, 0) && f.scheduler.reap_process(pid));
    CHECK(frames.free_frames() == pages);
}

void identities_and_reuse()
{
    Fixture f;
    const auto a = f.process(), peer = f.peer(a), b = f.process(), other = f.peer(b), c = f.process();
    CHECK(a < peer && peer < b && b < other && other < c);
    auto* p = f.scheduler.find(a);
    auto* thread = f.scheduler.find_thread(a, peer);
    thread->tls.clear_tid_address = 0x1234;
    thread->native_active = true;
    thread->native_frame.pc = 0x5555;
    CHECK(f.scheduler.activate_thread(a, peer));
    auto ticket = f.scheduler.register_current_wait(ThreadWaitReason::futex, 0x6789);
    CHECK(ticket);
    CHECK(thread->native_deadline.arm(10, 0, 20, false));
    auto remaining = f.scheduler.exit_thread(a, peer);
    CHECK(remaining && remaining.value() == 1);
    CHECK(thread->state == ProcessState::exited && !thread->native_active && !thread->syscall_pending);
    CHECK(!thread->native_deadline.armed() && !thread->wait_registration.active());
    CHECK(f.scheduler.current_pid() == 0 && f.scheduler.current_tid(0) == 0);
    CHECK(!f.scheduler.complete_wait(ticket.value(), WaitCompletion::ready));
    CHECK(!f.scheduler.activate_thread(a, peer));
    CHECK(!f.scheduler.exit_thread(a, peer));
    CHECK(f.scheduler.set_runnable(a));
    CHECK(thread->state == ProcessState::exited);
    const auto fresh = f.peer(a);
    CHECK(fresh > c && p->record_count() == 2 && !f.scheduler.find_thread(a, peer));
    thread = f.scheduler.find_thread(a, fresh);
    CHECK(thread && thread->native_frame.pc == 0 && !thread->tls.clear_tid_address);
    CHECK(!thread->wait_registration.active() && thread->wait_registration.ticket().generation == 0);
    CHECK(!f.scheduler.complete_wait(ticket.value(), WaitCompletion::timeout));
    for (unsigned iteration = 0; iteration < 1000; ++iteration)
    {
        const auto latest = p->thread_slot(1).tid;
        CHECK(f.scheduler.exit_thread(a, latest).value() == 1);
        CHECK(f.peer(a) > latest && p->record_count() == 2);
    }
}

void peer_lifetime_and_group_boundary()
{
    Fixture f;
    const auto pid = f.process(), a = f.peer(pid), b = f.peer(pid);
    auto* p = f.scheduler.find(pid);
    auto* second = f.scheduler.find_thread(pid, b);
    p->resources().program_break = 0x20000;
    p->resources().native_space = {.root = 0x8000, .slot = 3, .generation = 11};
    auto credentials = p->credentials();
    credentials.uid = 177;
    p->set_credentials(credentials);
    second->native_active = true;
    second->native_frame.pc = 0x9911;
    second->tls.clear_tid_address = 0x2211;
    CHECK(f.scheduler.activate_thread(pid, b));
    auto peer_wait = f.scheduler.register_current_wait(ThreadWaitReason::poll, 77);
    CHECK(peer_wait);
    CHECK(f.scheduler.activate_thread(pid, a));
    CHECK(f.scheduler.exit_thread(pid, a).value() == 2);
    CHECK(second->wait_registration.pending(peer_wait.value()));
    CHECK(second->native_frame.pc == 0x9911 && second->tls.clear_tid_address == 0x2211);
    CHECK(
        p->resources().program_break == 0x20000 && p->resources().native_space.root == 0x8000
        && p->credentials().uid == 177
    );
    // The leader can retire while its peer and process identity remain live.
    CHECK(f.scheduler.activate_thread(pid, pid));
    CHECK(f.scheduler.exit_thread(pid, pid).value() == 1);
    CHECK(p->state() == ProcessState::blocked && p->leader().state == ProcessState::exited);
    CHECK(f.scheduler.complete_wait(peer_wait.value(), WaitCompletion::ready));
    CHECK(p->state() == ProcessState::runnable);
    CHECK(f.scheduler.activate_thread(pid, b));
    CHECK(f.scheduler.current_tid(0) == b);
    CHECK(f.scheduler.exit_thread(pid, b).value() == 0);
    CHECK(p->state() == ProcessState::blocked && !f.scheduler.set_runnable(pid));
    CHECK(!f.scheduler.create_thread(pid, f.context));
    CHECK(!f.scheduler.fork_process(pid));
    CHECK(!f.scheduler.replace_image(pid, f.context, {}));
    CHECK(!f.scheduler.activate(pid));
    CHECK(p->resources().native_space.root == 0x8000);
    CHECK(!f.scheduler.reap_process(pid));
    // Only explicit group teardown publishes exit status; VM retirement remains
    // the native runtime's job, rather than an implicit scheduler side effect.
    CHECK(f.scheduler.exit_process(pid, 13));
    CHECK(p->state() == ProcessState::zombie && p->exit_code() == 13);
    CHECK(!f.scheduler.reap_process(pid));
    p->resources().native_space = {};
    CHECK(f.scheduler.reap_process(pid));
}

void capacity_and_cpu_ownership()
{
    Fixture f;
    const auto pid = f.process();
    std::array<ThreadId, max_threads_per_process> tids{pid};
    for (usize i = 1; i < tids.size(); ++i)
    {
        tids[i] = f.peer(pid);
    }
    CHECK(!f.scheduler.create_thread(pid, f.context));
    const auto next = f.process();
    CHECK(next == tids.back() + 1);
    CHECK(f.scheduler.configure_cpus(2));
    CHECK(f.scheduler.activate_thread(pid, tids[1], 1));
    auto wrong = f.scheduler.exit_thread(pid, tids[1], 0);
    CHECK(!wrong && wrong.status().code() == StatusCode::busy);
    CHECK(f.scheduler.find_thread(pid, tids[1])->state == ProcessState::running);
    CHECK(f.scheduler.current_tid(1) == tids[1]);
    CHECK(f.scheduler.activate_thread(pid, tids[2], 0));
    CHECK(f.scheduler.exit_thread(pid, tids[2], 0).value() == tids.size() - 1);
    CHECK(f.scheduler.current_tid(1) == tids[1] && f.scheduler.find(pid)->state() == ProcessState::running);
    CHECK(f.scheduler.exit_thread(pid, tids[1], 1).value() == tids.size() - 2);
    CHECK(f.scheduler.current_tid(1) == 0 && f.scheduler.cpu_stats(1).current_tid == 0);
    CHECK(!f.scheduler.exit_thread(pid, 999999));
    CHECK(!f.scheduler.exit_thread(next, pid));
    CHECK(!f.scheduler.exit_thread(pid, pid, 2));
}

void exhaustion_and_owned_resources()
{
    static_assert(max_task_id == 0x3fffffffU);
    static_assert((max_task_id & 0xc0000000U) == 0);
    Fixture f;
    const auto pid = f.process();
    auto* thread = f.scheduler.find_thread(pid, pid);
    thread->kernel_stack_top = 0x4000;
    CHECK(!f.scheduler.exit_thread(pid, pid));
    CHECK(thread->state == ProcessState::runnable && thread->kernel_stack_top == 0x4000);
    thread->kernel_stack_top = 0;
    SchedulerIdentityTestAccess::exhaust_after_one(f.scheduler);
    auto last = f.scheduler.create_thread(pid, f.context);
    CHECK(last && last.value() == max_task_id);
    CHECK(!f.scheduler.create_thread(pid, f.context));
    CHECK(!f.scheduler.create_process("exhausted", f.context));
    CHECK(f.scheduler.exit_thread(pid, last.value()).value() == 1);
    CHECK(!f.scheduler.create_thread(pid, f.context));
    CHECK(f.scheduler.find_thread(pid, pid)->tid == pid);
    Fixture final_process;
    SchedulerIdentityTestAccess::exhaust_after_one(final_process.scheduler);
    auto last_process = final_process.scheduler.create_process("last-owner", final_process.context);
    CHECK(last_process && last_process.value() == 0x3fffffffU);
    CHECK(!final_process.scheduler.create_thread(last_process.value(), final_process.context));
    CHECK(!final_process.scheduler.create_process("no-wrap", final_process.context));
}

void distinct_cpu_processes()
{
    Fixture f;
    const auto a = f.process(), b = f.process();
    CHECK(f.scheduler.configure_cpus(2));
    CHECK(f.scheduler.activate_thread(a, a, 0));
    CHECK(f.scheduler.activate_thread(b, b, 1));
    CHECK(f.scheduler.current_pid() == a && f.scheduler.current_thread()->owner == a);
    CHECK(f.scheduler.activate(0, 1));
    CHECK(f.scheduler.current_pid() == a);
    CHECK(f.scheduler.activate_thread(b, b, 1));
    CHECK(f.scheduler.exit_thread(b, b, 1).value() == 0);
    CHECK(f.scheduler.current_pid() == a && f.scheduler.current_pid(1) == 0);
    CHECK(f.scheduler.register_current_wait(ThreadWaitReason::poll, 99));
}

void prepared_thread_publication()
{
    Fixture f;
    const auto pid = f.process();
    auto* process = f.scheduler.find(pid);
    ThreadId failed_tid{};
    usize calls{};
    const auto before = process->record_count();
    auto failed = f.scheduler.create_thread_prepared(
        pid,
        f.context,
        [&](ThreadControlBlock& thread) -> Status
        {
            ++calls;
            failed_tid = thread.tid;
            CHECK(thread.owner == pid && thread.state == ProcessState::created);
            CHECK(!f.scheduler.find_thread(pid, thread.tid));
            CHECK(process->record_count() == before);
            return Status::no_memory("injected entry stack reservation failure");
        }
    );
    CHECK(!failed && failed.status().code() == StatusCode::no_memory && calls == 1);
    CHECK(process->record_count() == before && process->state() == ProcessState::runnable);
    auto prepared = f.scheduler.create_thread_prepared(
        pid,
        f.context,
        [&](ThreadControlBlock& thread) -> Status
        {
            ++calls;
            CHECK(thread.tid > failed_tid && !f.scheduler.find_thread(pid, thread.tid));
            CHECK(thread.state == ProcessState::created && process->record_count() == before);
            thread.native_frame.pc = 0x991199;
            thread.native_active = true;
            thread.tls.clear_tid_address = 0x8888;
            return Status::success();
        }
    );
    CHECK(prepared && calls == 2);
    auto* published = f.scheduler.find_thread(pid, prepared.value());
    CHECK(published && published->state == ProcessState::runnable && published->native_active);
    CHECK(published->native_frame.pc == 0x991199 && published->tls.clear_tid_address == 0x8888);
    while (process->record_count() != sched::max_threads_per_process)
    {
        CHECK(f.scheduler.create_thread(pid, f.context));
    }
    auto full = f.scheduler.create_thread_prepared(
        pid,
        f.context,
        [&](ThreadControlBlock&)
        {
            ++calls;
            return Status::success();
        }
    );
    CHECK(!full && full.status().code() == StatusCode::would_block && calls == 2);
    CHECK(!f.scheduler.create_thread_prepared(
        999999,
        f.context,
        [&](ThreadControlBlock&)
        {
            ++calls;
            return Status::success();
        }
    ));
    CHECK(calls == 2);
}

void entry_stack_lifetime_barriers()
{
    // Deliberately incomplete nonowning tokens exercise conservative scheduler
    // barriers independently of canonical pool validation by the native runtime.
    memory::KernelEntryStackPool identity;
    for (bool handle_only : {false, true})
    {
        Fixture f;
        const auto pid = f.process();
        const auto peer = f.peer(pid);
        auto* process = f.scheduler.find(pid);
        auto* thread = f.scheduler.find_thread(pid, peer);
        if (handle_only)
        {
            thread->entry_stack = {&identity, 0, 1};
        }
        else
        {
            thread->kernel_stack_top = 0x44000;
        }
        process->resources().program_break = 0x91919;
        auto result = f.scheduler.exit_thread(pid, peer);
        CHECK(!result && result.status().code() == StatusCode::busy);
        CHECK(thread->state == ProcessState::runnable);
        auto exec = f.scheduler.replace_image(pid, f.context, {});
        CHECK(!exec && exec.code() == StatusCode::busy);
        CHECK(process->record_count() == 2 && process->resources().program_break == 0x91919);
        CHECK(!f.scheduler.exit_process(pid, 77));
        CHECK(!f.scheduler.terminate_process(pid, 9));
        CHECK(process->state() == ProcessState::runnable && process->exit_code() == 0);
        process->set_state(ProcessState::zombie);
        CHECK(!f.scheduler.reap_process(pid));
        CHECK(f.scheduler.find_thread(pid, peer) == thread);
        process->set_state(ProcessState::runnable);
        while (process->record_count() != sched::max_threads_per_process)
        {
            CHECK(f.scheduler.create_thread(pid, f.context));
        }
        thread->state = ProcessState::exited;
        thread->slot_state = ThreadSlotState::exited;
        CHECK(!f.scheduler.create_thread(pid, f.context));
        CHECK(f.scheduler.find_thread(pid, peer) == thread);
        thread->entry_stack = {};
        thread->kernel_stack_top = 0;
        auto reused = f.scheduler.create_thread(pid, f.context);
        CHECK(reused && reused.value() != peer && !f.scheduler.find_thread(pid, peer));
        CHECK(f.scheduler.exit_process(pid, 77));
        CHECK(f.scheduler.reap_process(pid));
    }
}

void staged_fork_publication()
{
    Fixture f;
    const auto pid = f.process();
    memory::KernelEntryStackPool identity;
    auto* parent = f.scheduler.find(pid);
    parent->leader().entry_stack = {&identity, 7, 19};
    parent->leader().kernel_stack_top = 0x51510;
    parent->leader().tls.robust_list = 0x61610;
    parent->leader().tls.robust_list_length = 24;
    auto staged = f.scheduler.fork_process(pid, false);
    CHECK(staged);
    CHECK(!f.scheduler.find(staged.value()) && !f.scheduler.pin(staged.value()));
    CHECK(parent->children().empty() && !f.scheduler.slot_of(staged.value()));
    CHECK(!f.scheduler.process_group(pid, staged.value()) && !f.scheduler.session_id(pid, staged.value()));
    auto* child = f.scheduler.staged_fork(pid, staged.value());
    CHECK(child && child->state() == ProcessState::created && child->leader().state == ProcessState::created);
    CHECK(!child->leader().entry_stack.pool && child->leader().kernel_stack_top == 0);
    CHECK(child->leader().tls.robust_list == 0 && child->leader().tls.robust_list_length == 0);
    CHECK(parent->leader().tls.robust_list == 0x61610 && parent->leader().tls.robust_list_length == 24);
    CHECK(child->parent_pid() == pid);
    CHECK(!f.scheduler.thread_at(SchedulerState::handle_of(*child, child->leader())));
    CHECK(!f.scheduler.publish_fork(pid + 1, staged.value()));
    CHECK(f.scheduler.publish_fork(pid, staged.value()));
    CHECK(!f.scheduler.publish_fork(pid, staged.value()));
    CHECK(f.scheduler.find(staged.value()) == child && parent->children().size() == 1);
    CHECK(child->state() == ProcessState::runnable && child->leader().state == ProcessState::runnable);
    CHECK(f.scheduler.exit_process(staged.value(), 0));
    CHECK(f.scheduler.reap_process(staged.value()));
    auto abandoned = f.scheduler.fork_process(pid, false);
    CHECK(abandoned);
    CHECK(f.scheduler.discard_fork(pid, abandoned.value()));
    CHECK(!f.scheduler.staged_fork(pid, abandoned.value()) && parent->children().empty());
    auto ordinary = f.scheduler.fork_process(pid);
    CHECK(ordinary);
    CHECK(f.scheduler.find(ordinary.value())->state() == ProcessState::runnable);
}

// smp-scaling WP2: a reused TCB slot rejects the handles and wait tickets of
// the thread that held it, and nothing moves when slots are reused or reaped.
void slot_reuse_rejects_stale_handles_and_tickets()
{
    Fixture f;
    const auto a = f.process(), peer = f.peer(a), b = f.process();
    auto *pa = f.scheduler.find(a), *pb = f.scheduler.find(b);
    auto* peer_tcb = f.scheduler.find_thread(a, peer);
    const auto handle = SchedulerState::handle_of(*pa, *peer_tcb);
    CHECK(handle.valid() && handle.tid == peer && f.scheduler.thread_at(handle) == peer_tcb);
    CHECK(handle.index == thread_index(pa->process_slot(), 1));
    CHECK(f.scheduler.activate_thread(a, peer));
    auto ticket = f.scheduler.register_current_wait(ThreadWaitReason::futex, 1);
    CHECK(ticket && ticket.value().index == handle.index);
    // The completion finds the waiter by its slot.
    CHECK(
        f.scheduler.complete_wait(ticket.value(), WaitCompletion::ready) && peer_tcb->state == ProcessState::runnable
    );
    CHECK(f.scheduler.activate_thread(a, peer));
    ticket = f.scheduler.register_current_wait(ThreadWaitReason::futex, 2);
    CHECK(ticket);
    CHECK(f.scheduler.exit_thread(a, peer).value() == 1);
    CHECK(f.scheduler.thread_at(handle) == peer_tcb && peer_tcb->slot_state == ThreadSlotState::exited);
    // The same slot, a new thread: the old handle and ticket name nothing.
    const auto fresh = f.peer(a);
    CHECK(f.scheduler.find_thread(a, fresh) == peer_tcb && peer_tcb->slot_state == ThreadSlotState::live);
    CHECK(
        !f.scheduler.thread_at(handle) && f.scheduler.thread_at(SchedulerState::handle_of(*pa, *peer_tcb)) == peer_tcb
    );
    CHECK(!f.scheduler.complete_wait(ticket.value(), WaitCompletion::ready));
    CHECK(f.scheduler.activate_thread(a, fresh));
    const auto fresh_ticket = f.scheduler.register_current_wait(ThreadWaitReason::futex, 3);
    CHECK(fresh_ticket && fresh_ticket.value().index == handle.index && !(fresh_ticket.value() == ticket.value()));
    CHECK(
        !f.scheduler.complete_wait(ticket.value(), WaitCompletion::timeout) && peer_tcb->state == ProcessState::blocked
    );
    CHECK(f.scheduler.complete_wait(fresh_ticket.value(), WaitCompletion::ready));
    // A reaped process's slot is reused in place; no other PCB moves, and its
    // old handles and tickets are rejected in the new process.
    CHECK(f.scheduler.activate(0));
    CHECK(f.scheduler.activate_thread(a, a));
    const auto leader_ticket = f.scheduler.register_current_wait(ThreadWaitReason::child, 4);
    CHECK(leader_ticket);
    const auto leader_handle = SchedulerState::handle_of(*pa, pa->leader());
    const auto slot = pa->process_slot();
    CHECK(f.scheduler.exit_process(a, 0) && f.scheduler.reap_process(a));
    CHECK(!f.scheduler.find(a) && f.scheduler.find(b) == pb && !f.scheduler.slot_of(a));
    CHECK(
        !f.scheduler.thread_at(leader_handle)
        && !f.scheduler.complete_wait(leader_ticket.value(), WaitCompletion::ready)
    );
    // Allocation walks forward from the last slot; fill up to wrap onto `slot`.
    ProcessId reuser{};
    for (usize i = 0; i < max_processes && !reuser; ++i)
    {
        const auto pid = f.process();
        if (f.scheduler.find(pid)->process_slot() == slot)
        {
            reuser = pid;
        }
    }
    CHECK(reuser && f.scheduler.find(b) == pb);
    pa = f.scheduler.find(reuser);
    CHECK(pa && pa->process_slot() == slot);
    CHECK(!f.scheduler.thread_at(leader_handle) && !f.scheduler.thread_at(handle));
    CHECK(f.scheduler.thread_at(SchedulerState::handle_of(*pa, pa->leader())) == &pa->leader());
    CHECK(!f.scheduler.complete_wait(leader_ticket.value(), WaitCompletion::ready));
}

// A pinned slot outlives its reap: lookups no longer see the process, but the
// slot keeps its pid and PCB and is not reallocated until the last unpin.
void pin_holds_a_reaped_slot()
{
    Fixture f;
    const auto pid = f.process();
    auto* pcb = f.scheduler.find(pid);
    const auto slot = pcb->process_slot();
    auto pin = f.scheduler.pin(pid);
    CHECK(pin && pin.get() == pcb);
    auto second = f.scheduler.pin(pid);
    CHECK(second && second.get() == pcb);
    CHECK(f.scheduler.exit_process(pid, 3));
    // A zombie is still visible and pinnable.
    {
        auto zombie = f.scheduler.pin(pid);
        CHECK(zombie && zombie->state() == ProcessState::zombie);
    }
    CHECK(f.scheduler.reap_process(pid));
    CHECK(!f.scheduler.find(pid) && !f.scheduler.pin(pid) && f.scheduler.slot_of(pid) == slot);
    CHECK(pin->pid() == pid && pin->exit_code() == 3);
    // The reserved slot is skipped while every other slot is allocated.
    usize created = 0;
    for (auto next = f.scheduler.create_process("filler", f.context); next;
         next = f.scheduler.create_process("filler", f.context))
    {
        CHECK(f.scheduler.find(next.value())->process_slot() != slot);
        ++created;
    }
    CHECK(created == max_processes - 1 && f.scheduler.process_count() == max_processes - 1);
    second.release();
    CHECK(f.scheduler.slot_of(pid) == slot && !f.scheduler.create_process("still-pinned", f.context));
    pin = {};
    CHECK(!f.scheduler.slot_of(pid));
    const auto reuser = f.scheduler.create_process("after-unpin", f.context);
    CHECK(reuser && f.scheduler.find(reuser.value())->process_slot() == slot);
    // A pin of an unknown or free pid is empty and changes nothing.
    CHECK(!f.scheduler.pin(pid) && !f.scheduler.pin(0) && !f.scheduler.pin(max_task_id));
    // Reaping an unpinned process frees its slot at once.
    CHECK(f.scheduler.exit_process(reuser.value(), 0) && f.scheduler.reap_process(reuser.value()));
    CHECK(!f.scheduler.slot_of(reuser.value()));
}

// Live and recorded iteration over the fixed TCB slots: exited records keep
// their slot and are skipped by live_threads(); exec frees the siblings.
void exited_slot_iteration()
{
    Fixture f;
    const auto pid = f.process();
    std::array<ThreadId, 4> tids{pid, f.peer(pid), f.peer(pid), f.peer(pid)};
    auto* process = f.scheduler.find(pid);
    std::array<ThreadControlBlock*, 4> tcbs{};
    for (usize i = 0; i < tids.size(); ++i)
    {
        tcbs[i] = f.scheduler.find_thread(pid, tids[i]);
    }
    for (usize i = 0; i < tids.size(); ++i)
    {
        CHECK(&process->thread_slot(i) == tcbs[i]);
    }
    CHECK(f.scheduler.exit_thread(pid, tids[2]).value() == 3);
    CHECK(process->live_count() == 3 && process->record_count() == 4);
    std::array<ThreadId, 4> seen{};
    usize n = 0;
    for (const auto& thread : process->live_threads())
    {
        seen[n++] = thread.tid;
    }
    CHECK(n == 3 && seen[0] == tids[0] && seen[1] == tids[1] && seen[2] == tids[3]);
    n = 0;
    for (const auto& thread : process->thread_records())
    {
        seen[n++] = thread.tid;
    }
    CHECK(n == 4 && seen[2] == tids[2] && tcbs[2]->slot_state == ThreadSlotState::exited);
    CHECK(process->main_thread() == tcbs[0] && &process->leader() == tcbs[0]);
    // The leader's exit leaves its record in slot 0; the lowest live slot is main.
    CHECK(f.scheduler.exit_thread(pid, pid).value() == 2);
    CHECK(
        process->main_thread() == tcbs[1] && process->leader().tid == pid
        && process->leader().slot_state == ThreadSlotState::exited
    );
    CHECK(
        f.scheduler.find_thread_by_tid(tids[3]) == tcbs[3] && !f.scheduler.find_thread_by_tid(tids[2])
        && !f.scheduler.find_thread_by_tid(pid)
    );
    // A new thread takes the first reusable exited record (never the leader's).
    const auto fresh = f.peer(pid);
    CHECK(f.scheduler.find_thread(pid, fresh) == tcbs[2] && tcbs[1]->tid == tids[1] && tcbs[3]->tid == tids[3]);
    // Exec keeps slot 0 and frees every sibling slot in place.
    CHECK(f.scheduler.replace_image(pid, f.context, {}));
    CHECK(process->record_count() == 1 && process->live_count() == 1 && process->main_thread() == tcbs[0]);
    for (usize i = 1; i < process->thread_slots(); ++i)
    {
        CHECK(process->thread_slot(i).slot_state == ThreadSlotState::free);
    }
    // Process exit keeps every record, exited; the slot is a zombie until reap.
    const auto again = f.peer(pid);
    CHECK(f.scheduler.find_thread(pid, again) == tcbs[1]);
    CHECK(f.scheduler.exit_process(pid, 0));
    CHECK(process->live_count() == 0 && process->record_count() == 2 && !process->main_thread());
    CHECK(f.scheduler.process_count() == 1 && f.scheduler.find(pid) == process);
}

void uid_admission()
{
    Fixture f;
    auto& s = f.scheduler;
    const auto a = f.process(), b = f.process();
    s.set_uid_process_limit(2);
    CHECK(s.set_credentials(a, {.uid = 1000, .euid = 1000}));
    CHECK(s.set_credentials(b, {.uid = 2024, .euid = 1000}));
    auto pending = s.fork_process(a, false);
    CHECK(pending && !s.fork_process(a));
    CHECK(s.discard_fork(a, pending.value()));
    auto first = s.fork_process(a);
    CHECK(first && s.fork_process(a).status().code() == StatusCode::would_block);
    auto other = s.fork_process(b);
    CHECK(other && !s.fork_process(b));
    auto pin = s.pin(first.value());
    CHECK(pin && s.exit_process(first.value(), 0) && s.reap_process(first.value()));
    CHECK(!s.fork_process(a));
    pin.release();
    CHECK(s.fork_process(a));
    CHECK(s.set_credentials(other.value(), {.uid = 0, .euid = 0}) && s.fork_process(b));
}

void full_table_reuse()
{
    Fixture f;
    auto& s = f.scheduler;
    static bool refuse{};
    s.set_process_fields([](uptr, usize) -> Status { return refuse ? Status::no_memory("model refusal") : Status{}; });

    struct Reference
    {
        ProcessId pid{};
        ThreadId tid{};
    };

    std::array<Reference, max_processes> model{};
    auto insert = [&](usize i)
    {
        auto& expected = model[i];
        expected.pid = f.process();
        expected.tid = f.peer(expected.pid);
        CHECK(s.slot_of(expected.pid) == i);
    };
    for (usize i = 0; i < model.size(); ++i)
    {
        insert(i);
        if (i == 64 || i == 254 || i == 255 || i == 1023)
        {
            CHECK(s.process_count() == i + 1);
        }
    }
    u32 seed = 7167;
    for (usize turn = 0; turn < 2048; ++turn)
    {
        seed = seed * 1664525 + 1013904223;
        const auto index = (seed >> 12) % model.size();
        const auto old = model[index];
        auto pin = s.pin(old.pid);
        auto* peer = s.find_thread_by_tid(old.tid);
        CHECK(peer && pin && peer->owner == old.pid);
        const auto handle = SchedulerState::handle_of(*pin.get(), *peer);
        CHECK(s.exit_process(old.pid, 0) && s.reap_process(old.pid));
        CHECK(!s.thread_at(handle) && !s.find(old.pid) && !s.find_thread_by_tid(old.tid));
        CHECK(!s.create_process("pinned", f.context));
        pin.release();
        CHECK(!s.slot_of(old.pid));
        if (seed & 8)
        {
            refuse = true;
            CHECK(s.create_process("refused", f.context).status().code() == StatusCode::no_memory);
            refuse = false;
        }
        insert(index);
        CHECK(!s.thread_at(handle) && !s.find_record(old.tid));
        if (!(turn % 31))
        {
            usize n = 0;
            for (auto& process : s.processes())
            {
                CHECK(n < model.size() && process.pid() == model[n].pid && process.live_count() == 2);
                CHECK(s.find_thread_by_tid(model[n].tid) == &process.thread_slot(1));
                ++n;
            }
            CHECK(n == model.size());
        }
    }
}

void full_adoption()
{
    Fixture f;
    auto& s = f.scheduler;
    const arch::CpuContext user{.mode = arch::PrivilegeMode::user};
    auto init = s.create_init_process(user);
    auto parent = s.create_user_process("parent", user);
    CHECK(init && parent && s.set_runnable(init.value()) && s.set_runnable(parent.value()));
    std::array<ProcessId, max_processes - 2> children{};
    for (auto& child : children)
    {
        auto born = s.fork_process(parent.value());
        CHECK(born);
        child = born.value();
    }
    CHECK(!s.fork_process(parent.value()) && s.exit_process(parent.value(), 0));
    auto* adopter = s.find(init.value());
    CHECK(adopter && adopter->children().size() == children.size());
    usize n = 0;
    for (auto pid : adopter->children())
    {
        CHECK(pid == children[n++] && s.find(pid)->parent_pid() == init.value());
    }
    CHECK(s.reap_process(parent.value()) && s.fork_process(init.value()));
}

int main()
{
    uid_admission();
    full_table_reuse();
    full_adoption();
    charged_process_lifetime();
    thread_banks();
    identities_and_reuse();
    peer_lifetime_and_group_boundary();
    capacity_and_cpu_ownership();
    exhaustion_and_owned_resources();
    distinct_cpu_processes();
    prepared_thread_publication();
    entry_stack_lifetime_barriers();
    staged_fork_publication();
    slot_reuse_rejects_stale_handles_and_tickets();
    pin_holds_a_reaped_slot();
    exited_slot_iteration();
    std::printf("PASS thread lifecycle checks=%zu guest=0 smp=0\n", checks);
}
