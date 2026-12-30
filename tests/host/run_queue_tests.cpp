#include "ok/audio/node.hpp"
#include "ok/sched/run_queue.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/bringup.hpp"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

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

// A lock whose state is visible, so a contended try_lock can be forced. Only
// one queue in this suite uses it.
struct ObservedLock
{
    static inline bool held{};
    static inline usize acquisitions{};

    void lock()
    {
        held = true;
        ++acquisitions;
    }

    void unlock()
    {
        held = false;
    }

    bool try_lock()
    {
        if (held)
        {
            return false;
        }
        lock();
        return true;
    }
};

static_assert(RunQueue<CpuRunQueue<8>>);
static_assert(RunQueue<CpuRunQueue<8, ObservedLock>>);
static_assert(RunQueue<SchedulerRunQueue>);
static_assert(SchedulerRunQueue::capacity() == max_processes * max_threads_per_process);
static_assert(!std::is_copy_constructible_v<CpuRunQueue<8>>);
static_assert(!std::is_polymorphic_v<Scheduler>);
// Kernel globals run no dynamic initializers.
constinit CpuRunQueue<8> constinit_queue;
constinit smp::PerCpu<SchedulerRunQueue> constinit_queues;

void test_queue_fifo_overflow_and_removal()
{
    CHECK(constinit_queue.empty() && constinit_queues.get(smp::max_cpus - 1).empty());
    auto queue = std::make_unique<CpuRunQueue<4, ObservedLock>>();
    CHECK(queue->empty() && !queue->pop());
    for (u64 id = 1; id <= 4; ++id)
    {
        CHECK(queue->push({id, id * 10}));
    }
    CHECK(queue->push({5, 50}).code() == StatusCode::overflow);
    CHECK(queue->size() == 4 && !queue->contains({5, 50}));
    CHECK(queue->contains({3, 30}) && !queue->contains({3, 31}));
    CHECK(queue->remove({2, 20}) && !queue->remove({2, 20}) && queue->size() == 3);
    const auto first = queue->pop();
    CHECK(first && *first == (ThreadRef{1, 10}));
    // Wrap the ring several times; FIFO order survives removal in the middle.
    for (u64 id = 6; id <= 40; ++id)
    {
        CHECK(queue->push({id, id * 10}));
        CHECK(queue->size() == 3);
        const auto popped = queue->pop();
        CHECK(popped && popped->pid == id - (id == 6 ? 3 : id == 7 ? 3 : 2));
    }
    CHECK(queue->size() == 2);
    CHECK(queue->push({41, 410}) && queue->push({42, 420}));
    CHECK(queue->remove({40, 400}));
    std::array<u64, 3> order{};
    for (auto& pid : order)
    {
        const auto popped = queue->pop();
        CHECK(popped);
        pid = popped->pid;
    }
    CHECK(order == (std::array<u64, 3>{39, 41, 42}) && queue->empty() && !ObservedLock::held);

    CHECK(queue->push({1, 1}) && queue->push({2, 2}) && queue->push({3, 3}));
    const auto taken = queue->try_take_first([](ThreadRef ref) { return ref.pid >= 2; });
    CHECK(taken && taken->pid == 2 && queue->size() == 2 && !ObservedLock::held);
    CHECK(!queue->try_take_first([](ThreadRef) { return false; }) && queue->size() == 2);
    // A contended victim is skipped rather than waited for.
    ObservedLock::held = true;
    const auto before = ObservedLock::acquisitions;
    CHECK(!queue->try_take_first(AnyThreadRef{}) && queue->size() == 2 && ObservedLock::acquisitions == before);
    ObservedLock::held = false;
    const auto oldest = queue->pop();
    CHECK(oldest && oldest->pid == 1);
}

struct Fixture
{
    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};

    explicit Fixture(usize cpus = 4, u32 online = 0xf)
    {
        CHECK(scheduler.configure_cpus(cpus));
        CHECK(scheduler.set_online_cpus(online));
    }

    // Unless `fresh`, the thread has a history on CPU 0, which placement
    // prefers while its affinity allows CPU 0.
    ProcessId create(u16 affinity = cpu_affinity_any, bool fresh = false)
    {
        auto process = scheduler.create_process("queued", context);
        CHECK(process);
        CHECK(scheduler.set_runnable(process.value()));
        if (affinity != cpu_affinity_any)
        {
            CHECK(scheduler.set_cpu_affinity(process.value(), affinity));
        }
        if (!fresh)
        {
            thread(process.value()).dispatch_count = 1;
        }
        return process.value();
    }

    // A thread confined by its own mask (sched_setaffinity); the process mask
    // stays every CPU, so offlining a CPU breaks the thread's affinity
    // instead of being refused.
    ProcessId create_pinned(u16 thread_mask, bool fresh = false)
    {
        const auto pid = create(cpu_affinity_any, fresh);
        CHECK(scheduler.set_thread_affinity(*scheduler.find(pid), thread(pid), thread_mask));
        return pid;
    }

    // A further thread with a history on CPU 0, like create().
    Result<ThreadId> create_thread(ProcessId pid)
    {
        auto created = scheduler.create_thread(pid, context);
        if (created)
        {
            thread(pid, created.value()).dispatch_count = 1;
        }
        return created;
    }

    ThreadControlBlock& thread(ProcessId pid, ThreadId tid = 0)
    {
        auto* found = scheduler.find_thread(pid, tid ? tid : pid);
        CHECK(found);
        return *found;
    }

    // The thread's own mask (a process slot word).
    u16 mask(ProcessId pid, ThreadId tid = 0)
    {
        return scheduler.thread_affinity(*scheduler.find(pid), thread(pid, tid));
    }

    smp::CpuId enqueue(ProcessId pid, ThreadId tid = 0)
    {
        CHECK(scheduler.enqueue_thread(pid, tid ? tid : pid));
        return thread(pid, tid).queued_cpu;
    }

    ProcessId dequeue(smp::CpuId cpu)
    {
        const auto ref = scheduler.dequeue_thread(cpu);
        if (!ref)
        {
            return 0;
        }
        CHECK(thread(ref->pid, ref->tid).queued_cpu == no_cpu);
        return ref->pid;
    }

    usize length(smp::CpuId cpu) const
    {
        return scheduler.run_queue(cpu).size();
    }

    // Every live queue entry is recorded by its thread, and every recorded entry exists once.
    void check_consistent()
    {
        usize entries = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            entries += length(cpu);
        }
        usize recorded = 0;
        for (const auto& process : scheduler.processes())
        {
            for (const auto& thread : process.thread_records())
            {
                if (thread.queued_cpu != no_cpu)
                {
                    ++recorded;
                    CHECK(scheduler.queued_on(thread.queued_cpu, {process.pid(), thread.tid}));
                }
            }
        }
        CHECK(recorded == entries);
    }
};

void test_online_mask()
{
    auto owned = std::make_unique<Scheduler>();
    auto& scheduler = *owned;
    CHECK(scheduler.online_cpus() == 1);
    CHECK(scheduler.configure_cpus(4) && scheduler.online_cpus() == 1);
    CHECK(scheduler.set_online_cpus(0x2).code() == StatusCode::invalid_argument);
    CHECK(scheduler.set_online_cpus(0x1f).code() == StatusCode::invalid_argument);
    CHECK(scheduler.set_online_cpus(0xf) && scheduler.online_cpus() == 0xf);
    CHECK(scheduler.configure_cpus(2) && scheduler.online_cpus() == 0x3);
    CHECK(!scheduler.dequeue_thread(2) && !scheduler.dequeue_thread(smp::max_cpus));
}

void test_placement()
{
    Fixture f;
    const auto first = f.create();
    CHECK(f.enqueue(first) == 0);
    CHECK(f.scheduler.enqueue_thread(first, first) && f.length(0) == 1);
    CHECK(f.scheduler.enqueue_thread(first, 999).code() == StatusCode::not_found);
    CHECK(f.scheduler.enqueue_thread(999, 999).code() == StatusCode::not_found);

    // The last CPU wins while it is online and allowed.
    const auto warm = f.create();
    CHECK(f.scheduler.mark_on_cpu(warm, warm, 2));
    CHECK(f.scheduler.enqueue_thread(warm, warm) && f.length(2) == 0 && f.thread(warm).queued_cpu == no_cpu);
    CHECK(f.scheduler.clear_on_cpu(warm, warm, 2) && f.thread(warm).last_cpu == 2);
    CHECK(f.enqueue(warm) == 2);

    // Affinity excludes the last CPU: shortest allowed queue, lowest id on a tie.
    const auto pinned = f.create(0x8);
    CHECK(f.enqueue(pinned) == 3);
    const auto spread = f.create(0xe);
    CHECK(f.enqueue(spread) == 1);
    const auto tie = f.create(0xe);
    CHECK(f.enqueue(tie) == 1);
    const auto shortest = f.create(0xe);
    CHECK(f.enqueue(shortest) == 2);
    CHECK(f.length(0) == 1 && f.length(1) == 2 && f.length(2) == 2 && f.length(3) == 1);

    // No allowed CPU online: never an offline queue. CPU 0 keeps the entry
    // but does not run it; a CPU it allows takes it once online.
    CHECK(f.scheduler.set_online_cpus(0x3));
    const auto waiting = f.create(0xc);
    CHECK(f.enqueue(waiting) == 0);
    CHECK(f.dequeue(1) == spread && f.dequeue(1) == tie && f.dequeue(1) == first);
    CHECK(f.dequeue(1) == 0 && f.dequeue(0) == 0 && f.length(2) == 2);
    CHECK(f.length(0) == 1 && f.thread(waiting).queued_cpu == 0);
    CHECK(f.scheduler.set_online_cpus(0xf));
    CHECK(f.dequeue(2) == warm);
    CHECK(f.dequeue(3) == pinned && f.dequeue(3) == waiting && f.length(0) == 0);
    f.check_consistent();

    // A thread that is not runnable is refused; one on a CPU is left alone.
    const auto blocked = f.create();
    CHECK(f.scheduler.block_process(blocked));
    CHECK(f.scheduler.enqueue_thread(blocked, blocked).code() == StatusCode::invalid_argument);
    CHECK(f.thread(blocked).queued_cpu == no_cpu);

    // Threads that never ran spread over the online queues.
    Fixture fresh;
    for (unsigned i = 0; i < 4; ++i)
    {
        CHECK(fresh.enqueue(fresh.create(cpu_affinity_any, true)) == i);
    }
    CHECK(fresh.length(0) == 1 && fresh.length(1) == 1 && fresh.length(2) == 1 && fresh.length(3) == 1);
}

void test_stealing()
{
    Fixture f;
    const auto pinned = f.create(0x1);
    const auto movable = f.create();
    const auto other = f.create();
    CHECK(f.enqueue(pinned) == 0 && f.enqueue(movable) == 0 && f.enqueue(other) == 0);
    // Steals the oldest entry the thief may run; the victim keeps the rest in order.
    CHECK(f.dequeue(1) == movable);
    CHECK(f.length(0) == 2 && f.thread(pinned).queued_cpu == 0 && f.thread(other).queued_cpu == 0);
    CHECK(f.scheduler.queued_on(0, {pinned, pinned}) && f.scheduler.queued_on(0, {other, other}));
    CHECK(f.dequeue(2) == other);
    CHECK(f.dequeue(3) == 0 && f.length(0) == 1 && f.thread(pinned).queued_cpu == 0);
    CHECK(f.dequeue(0) == pinned && f.dequeue(0) == 0);
    f.check_consistent();

    // The longest victim is tried first; an ineligible one falls back to the next.
    std::array<ProcessId, 3> crowd{};
    for (auto& pid : crowd)
    {
        pid = f.create(0x4);
        CHECK(f.enqueue(pid) == 2);
    }
    const auto lone = f.create(0x8);
    CHECK(f.enqueue(lone) == 3);
    CHECK(f.scheduler.set_cpu_affinity(lone, cpu_affinity_any));
    CHECK(f.dequeue(1) == lone && f.length(2) == 3);
    for (const auto pid : crowd)
    {
        CHECK(f.scheduler.set_cpu_affinity(pid, cpu_affinity_any));
    }
    CHECK(f.dequeue(1) == crowd[0] && f.length(2) == 2);
    // Offline queues are never victims.
    CHECK(f.scheduler.set_online_cpus(0x3));
    CHECK(f.dequeue(1) == 0 && f.length(2) == 2);
    f.check_consistent();
}

void test_stale_entries()
{
    Fixture f;
    const auto sleeper = f.create();
    const auto runner = f.create();
    CHECK(f.enqueue(sleeper) == 0 && f.enqueue(runner) == 0);
    CHECK(f.scheduler.block_process(sleeper));
    // The blocked entry is discarded and its record cleared.
    CHECK(f.dequeue(0) == runner && f.thread(sleeper).queued_cpu == no_cpu && f.length(0) == 0);

    // An entry that went stale and became runnable again is still the one entry.
    CHECK(f.enqueue(runner) == 0);
    CHECK(f.scheduler.block_process(runner));
    CHECK(f.scheduler.set_runnable(runner));
    CHECK(f.enqueue(runner) == 0 && f.length(0) == 1);
    CHECK(f.dequeue(0) == runner && f.length(0) == 0);

    // A changed affinity moves the entry instead of dropping it.
    CHECK(f.enqueue(runner) == 0);
    CHECK(f.scheduler.set_cpu_affinity(runner, 0x2));
    CHECK(f.dequeue(0) == 0 && f.thread(runner).queued_cpu == 1 && f.length(1) == 1);
    CHECK(f.dequeue(1) == runner);

    // Dispatch through the policy path drops the dispatched thread's entry.
    CHECK(f.scheduler.set_runnable(sleeper));
    CHECK(f.enqueue(sleeper) == 0);
    CHECK(f.scheduler.activate(sleeper, 0) && f.length(0) == 0 && f.thread(sleeper).queued_cpu == no_cpu);
    f.check_consistent();
}

void test_exit_and_erase_clean_queues()
{
    Fixture f;
    const auto group = f.create();
    const auto worker = f.create_thread(group);
    CHECK(worker);
    CHECK(f.enqueue(group) == 0 && f.enqueue(group, worker.value()) == 0);
    CHECK(f.scheduler.exit_thread(group, worker.value()));
    CHECK(f.length(0) == 1 && !f.scheduler.queued_on(0, {group, worker.value()}));

    // Exec retires every other thread and its entry.
    const auto second = f.create_thread(group);
    CHECK(second && f.enqueue(group, second.value()) == 0 && f.length(0) == 2);
    CHECK(f.scheduler.replace_image(group, f.context, {}));
    CHECK(f.length(0) == 1 && f.scheduler.queued_on(0, {group, group}));

    // Process exit removes the entries; reaping frees the slot in place and
    // moves nothing under live entries.
    const auto survivor = f.create();
    CHECK(f.enqueue(survivor) == 0);
    const auto* kept = f.scheduler.find(survivor);
    CHECK(f.scheduler.exit_process(group, 0));
    CHECK(f.length(0) == 1 && !f.scheduler.queued_on(0, {group, group}));
    CHECK(f.scheduler.reap_process(group));
    CHECK(f.scheduler.find(group) == nullptr && f.scheduler.find(survivor) == kept);
    CHECK((*f.scheduler.processes().begin()).pid() == survivor && f.scheduler.process_count() == 1);
    CHECK(f.dequeue(0) == survivor);

    // kill_process exits and erases in one step.
    const auto doomed = f.create();
    CHECK(f.enqueue(doomed) == 0);
    CHECK(f.scheduler.kill_process(doomed) && f.length(0) == 0);

    // A retired thread slot reused by create_thread carries no entry.
    const auto host = f.create();
    const auto retiring = f.create_thread(host);
    CHECK(retiring && f.enqueue(host, retiring.value()) == 0);
    CHECK(f.scheduler.exit_thread(host, retiring.value()) && f.length(0) == 0);
    const auto reused = f.create_thread(host);
    CHECK(reused && f.thread(host, reused.value()).queued_cpu == no_cpu);
    f.check_consistent();

    // Shrinking the CPU set moves entries off removed CPUs.
    const auto far = f.create(0x8);
    CHECK(f.enqueue(far) == 3);
    const auto near = f.create(0x4);
    CHECK(f.enqueue(near) == 2);
    CHECK(f.scheduler.set_cpu_affinity(near, cpu_affinity_any));
    CHECK(f.scheduler.configure_cpus(2) && f.scheduler.online_cpus() == 0x3);
    CHECK(f.length(2) == 0 && f.length(3) == 0);
    CHECK(f.thread(far).queued_cpu == 0 && f.thread(near).queued_cpu < 2);
    // An affinity naming no configured CPU runs on CPU 0.
    CHECK(f.scheduler.dequeue_thread(1).value_or(ThreadRef{}).pid != far);
    while (const auto ref = f.scheduler.dequeue_thread(0))
    {
        CHECK(ref->pid == far || ref->pid == near || ref->pid == host);
    }
    CHECK(f.scheduler.mark_on_cpu(far, far, 0));
    f.check_consistent();
}

void test_mark_on_cpu()
{
    Fixture f(4, 0x7);
    const auto owner = f.create();
    const auto rival = f.create();
    CHECK(f.enqueue(owner) == 0);
    CHECK(f.scheduler.mark_on_cpu(owner, owner, 1));
    auto& thread = f.thread(owner);
    CHECK(thread.on_cpu == 1 && thread.last_cpu == 1 && thread.queued_cpu == no_cpu && f.length(0) == 0);
    CHECK(thread.state == ProcessState::running && f.scheduler.find(owner)->state() == ProcessState::running);
    CHECK(f.scheduler.current_pid(1) == owner && f.scheduler.current_tid(1) == owner);
    CHECK(f.scheduler.mark_on_cpu(owner, owner, 1));
    CHECK(f.scheduler.mark_on_cpu(owner, owner, 2).code() == StatusCode::busy);
    CHECK(f.scheduler.mark_on_cpu(rival, rival, 1).code() == StatusCode::busy);
    CHECK(f.scheduler.mark_on_cpu(rival, rival, 3).code() == StatusCode::invalid_argument);
    CHECK(f.scheduler.mark_on_cpu(rival, 999, 2).code() == StatusCode::not_found);
    CHECK(f.scheduler.enqueue_thread(owner, owner) && thread.queued_cpu == no_cpu);
    // The previous slot scan is now the on_cpu record; its callers keep their answers.
    CHECK(!f.scheduler.activate_thread(owner, owner, 2));
    CHECK(f.scheduler.exit_thread(owner, owner, 2).status().code() == StatusCode::busy);
    CHECK(f.scheduler.clear_on_cpu(owner, owner, 2).code() == StatusCode::invalid_argument);
    CHECK(f.scheduler.clear_on_cpu(owner, owner, 1));
    CHECK(thread.on_cpu == no_cpu && thread.state == ProcessState::runnable && f.scheduler.current_pid(1) == 0);
    CHECK(f.scheduler.find(owner)->state() == ProcessState::runnable);
    CHECK(f.scheduler.mark_on_cpu(owner, owner, 2) && f.scheduler.current_tid(2) == owner);

    // A blocked thread cannot be marked.
    CHECK(f.scheduler.block_process(rival));
    CHECK(f.scheduler.mark_on_cpu(rival, rival, 1).code() == StatusCode::invalid_argument);
    // Only the owner CPU may give up its binding.
    CHECK(f.scheduler.block_process(owner).code() == StatusCode::busy);
    CHECK(thread.on_cpu == 2 && f.scheduler.current_pid(2) == owner && thread.state == ProcessState::running);
    CHECK(f.scheduler.clear_on_cpu(owner, owner, 2));
    CHECK(f.scheduler.mark_on_cpu(owner, owner, 0));
    CHECK(f.scheduler.block_process(owner) && thread.on_cpu == no_cpu && f.scheduler.current_pid(0) == 0);
    CHECK(thread.state == ProcessState::blocked);
    f.check_consistent();
}

void test_two_threads_one_process()
{
    Fixture f(2, 0x3);
    const auto group = f.create();
    const auto peer = f.create_thread(group);
    const auto other = f.create();
    const auto third = f.create();
    CHECK(peer);
    CHECK(f.scheduler.activate_thread(group, group, 0) && f.scheduler.activate_thread(group, peer.value(), 1));
    CHECK(f.thread(group).on_cpu == 0 && f.thread(group, peer.value()).on_cpu == 1);
    // Preempting one thread keeps the process running while its peer runs.
    CHECK(f.scheduler.activate(other, 0));
    CHECK(f.thread(group).state == ProcessState::runnable && f.thread(group).on_cpu == no_cpu);
    CHECK(f.scheduler.find(group)->state() == ProcessState::running);
    CHECK(f.scheduler.activate(third, 1));
    CHECK(f.scheduler.find(group)->state() == ProcessState::runnable);
    CHECK(f.thread(group, peer.value()).state == ProcessState::runnable);

    // The queue-driven pair behaves the same.
    CHECK(f.scheduler.activate(0, 0) && f.scheduler.activate(0, 1));
    CHECK(f.scheduler.mark_on_cpu(group, group, 0) && f.scheduler.mark_on_cpu(group, peer.value(), 1));
    CHECK(f.scheduler.clear_on_cpu(group, group, 0));
    CHECK(f.scheduler.find(group)->state() == ProcessState::running);
    CHECK(f.scheduler.clear_on_cpu(group, peer.value(), 1));
    CHECK(f.scheduler.find(group)->state() == ProcessState::runnable);

    // One CPU: preemption makes the process runnable exactly as before.
    Fixture single(1, 0x1);
    const auto first = single.create();
    const auto second = single.create();
    CHECK(single.scheduler.activate(first, 0) && single.scheduler.activate(second, 0));
    CHECK(single.scheduler.find(first)->state() == ProcessState::runnable);
    CHECK(single.thread(first).state == ProcessState::runnable && single.thread(first).on_cpu == no_cpu);
    CHECK(single.thread(second).on_cpu == 0 && single.scheduler.current_pid() == second);
}

// Job control: a stopped process is never queued, stolen, marked or
// activated; an entry queued before the stop is discarded when its own CPU
// pops it and dropped when hotplug places it again. SIGCONT makes it eligible.
void test_stopped_processes()
{
    Fixture f;
    const auto stopped = f.create();
    const auto other = f.create();
    CHECK(f.enqueue(stopped) == 0 && f.enqueue(other) == 0);
    CHECK(f.scheduler.stop_process(stopped, 19));
    // Another CPU steals past it; with nothing else eligible it steals nothing.
    CHECK(f.dequeue(1) == other);
    CHECK(f.dequeue(2) == 0 && f.thread(stopped).queued_cpu == 0 && f.length(0) == 1);
    // Its own CPU discards the entry and clears the record.
    CHECK(f.dequeue(0) == 0 && f.thread(stopped).queued_cpu == no_cpu && f.length(0) == 0);
    CHECK(f.scheduler.enqueue_thread(stopped, stopped).code() == StatusCode::invalid_argument);
    CHECK(f.thread(stopped).queued_cpu == no_cpu && f.length(0) == 0);
    CHECK(f.scheduler.mark_on_cpu(stopped, stopped, 3).code() == StatusCode::invalid_argument);
    CHECK(!f.scheduler.activate_thread(stopped, stopped, 3));
    CHECK(f.thread(stopped).on_cpu == no_cpu && f.scheduler.current_pid(3) == 0);

    // A thread stopped while it ran is not queued again once it leaves its CPU.
    CHECK(f.scheduler.continue_process(stopped));
    CHECK(f.scheduler.mark_on_cpu(stopped, stopped, 2));
    CHECK(f.scheduler.stop_process(stopped, 20));
    CHECK(f.scheduler.clear_on_cpu(stopped, stopped, 2));
    CHECK(f.scheduler.enqueue_thread(stopped, stopped).code() == StatusCode::invalid_argument);

    // Hotplug drops the entry of a process stopped while queued on the leaving
    // CPU (confined by its thread mask: a process mask would refuse the offline).
    const auto far = f.create_pinned(0x8);
    CHECK(f.enqueue(far) == 3);
    CHECK(f.scheduler.stop_process(far, 19));
    CHECK(f.scheduler.offline_cpu(3) && f.thread(far).queued_cpu == no_cpu);
    for (smp::CpuId cpu = 0; cpu < 4; ++cpu)
    {
        CHECK(f.length(cpu) == 0);
    }
    CHECK(f.scheduler.online_cpu(3));
    f.check_consistent();

    // Continued, both are queued and dispatched again.
    CHECK(f.scheduler.continue_process(stopped) && f.scheduler.continue_process(far));
    CHECK(f.enqueue(stopped) == 2 && f.enqueue(far) == 3);
    CHECK(f.dequeue(1) == stopped && f.dequeue(3) == far);
    CHECK(f.scheduler.mark_on_cpu(stopped, stopped, 1) && f.scheduler.mark_on_cpu(far, far, 3));
    f.check_consistent();
}

// CPU hotplug: a CPU leaving moves its queue to online CPUs, keeps no entry
// and is never selected; every runnable thread stays queued exactly once.
void test_hotplug()
{
    Fixture f;
    CHECK(f.scheduler.offline_cpu(0).code() == StatusCode::invalid_argument);
    CHECK(f.scheduler.offline_cpu(4).code() == StatusCode::invalid_argument);
    CHECK(f.scheduler.online_cpu(4).code() == StatusCode::invalid_argument);
    // A process mask is kernel placement policy: it must keep an online CPU,
    // so offlining its last one is refused and changes nothing.
    const auto kernel_pinned = f.create(0x8, true);
    CHECK(f.enqueue(kernel_pinned) == 3);
    CHECK(f.scheduler.offline_cpu(3).code() == StatusCode::busy && f.scheduler.online_cpus() == 0xf);
    CHECK(f.thread(kernel_pinned).queued_cpu == 3 && f.length(3) == 1);
    CHECK(f.dequeue(3) == kernel_pinned && f.scheduler.exit_process(kernel_pinned, 0));
    // Thread masks do not refuse: such a thread's affinity breaks instead.
    std::vector<ProcessId> all{};
    for (const u16 affinity : {cpu_affinity_any, u16{0x8}, u16{0xc}, u16{0x2}, cpu_affinity_any, u16{0x8}})
    {
        all.push_back(f.create_pinned(affinity, true));
    }
    for (const auto pid : all)
    {
        CHECK(f.enqueue(pid) < 4);
    }
    const auto pinned = all[1];
    CHECK(f.thread(pinned).queued_cpu == 3 && f.length(3) >= 2);
    // A thread running on the leaving CPU keeps its slot until it vacates it.
    const auto running = f.create(cpu_affinity_any, true);
    CHECK(f.scheduler.mark_on_cpu(running, running, 3));
    // A stale entry (its thread blocked) is dropped, not placed again.
    const auto stale = f.create_pinned(0x8, true);
    CHECK(f.enqueue(stale) == 3);
    CHECK(f.scheduler.block_process(stale));

    CHECK(f.scheduler.offline_cpu(3) && f.scheduler.online_cpus() == 0x7);
    CHECK(f.length(3) == 0 && f.thread(stale).queued_cpu == no_cpu);
    for (const auto pid : all)
    {
        CHECK(f.thread(pid).queued_cpu < 3);
    }
    // The two threads confined to CPU 3 lost their only CPU: their masks reset
    // and each is recorded once; the CPU 2-3 thread keeps CPU 2. The blocked
    // one breaks only when it is placed again.
    CHECK(f.mask(pinned) == cpu_affinity_any && f.mask(all[5]) == cpu_affinity_any);
    CHECK(f.mask(all[2]) == 0xc && f.thread(all[2]).queued_cpu == 2);
    CHECK(f.mask(stale) == 0x8 && f.scheduler.affinity_broken() == 2);
    for (const auto expected : {pinned, all[5]})
    {
        const auto broken = f.scheduler.take_affinity_broken();
        CHECK(broken && broken->pid == expected && broken->tid == expected && broken->cpu == 3);
    }
    CHECK(!f.scheduler.take_affinity_broken());
    f.check_consistent();
    CHECK(f.thread(running).on_cpu == 3 && f.scheduler.current_tid(3) == running);
    CHECK(!f.scheduler.dequeue_thread(3));
    CHECK(f.scheduler.mark_on_cpu(all[0], all[0], 3).code() == StatusCode::invalid_argument);
    // Its last CPU went offline: placement picks an online one.
    CHECK(f.scheduler.clear_on_cpu(running, running, 3) && f.thread(running).last_cpu == 3);
    CHECK(f.enqueue(running) < 3);

    // Dequeue everything the online CPUs may run: each thread exactly once,
    // the broken ones included; nothing waits for CPU 3.
    std::vector<ProcessId> taken{};
    for (bool progress = true; progress;)
    {
        progress = false;
        for (smp::CpuId cpu = 0; cpu < 3; ++cpu)
        {
            if (const auto pid = f.dequeue(cpu))
            {
                taken.push_back(pid);
                progress = true;
            }
        }
    }
    std::sort(taken.begin(), taken.end());
    CHECK(std::adjacent_find(taken.begin(), taken.end()) == taken.end() && taken.size() == all.size() + 1);
    for (smp::CpuId cpu = 0; cpu < 4; ++cpu)
    {
        CHECK(f.length(cpu) == 0);
    }
    f.check_consistent();

    // Back online: CPU 3 starts empty; the reset masks stay reset.
    CHECK(f.scheduler.online_cpu(3) && f.scheduler.online_cpus() == 0xf);
    CHECK(f.dequeue(3) == 0 && f.mask(pinned) == cpu_affinity_any);
    f.check_consistent();

    // Repeated cycles of every secondary with traffic in between: no entry on
    // an offline queue, no placement on an offline CPU, nothing lost or doubled.
    Fixture g;
    std::vector<ProcessId> threads{};
    for (unsigned i = 0; i < 24; ++i)
    {
        threads.push_back(g.create_pinned(i % 5 == 0 ? u16(1u << (i % 4)) : cpu_affinity_any, i % 3 == 0));
    }
    u32 online = 0xf;
    unsigned seed = 7;
    std::vector<ProcessId> running_set{};
    for (unsigned round = 0; round < 400; ++round)
    {
        seed = seed * 1103515245u + 12345u;
        const auto cpu = static_cast<smp::CpuId>(1 + (seed >> 16) % 3);
        if ((online & (1u << cpu)) != 0)
        {
            CHECK(g.scheduler.offline_cpu(cpu));
            online &= ~(1u << cpu);
        }
        else
        {
            CHECK(g.scheduler.online_cpu(cpu));
            online |= 1u << cpu;
        }
        CHECK(g.scheduler.online_cpus() == online);
        for (const auto pid : threads)
        {
            if (std::find(running_set.begin(), running_set.end(), pid) == running_set.end())
            {
                CHECK(g.scheduler.enqueue_thread(pid, pid));
                const auto placed = g.thread(pid).queued_cpu;
                CHECK(placed < 4 && (online & (1u << placed)) != 0);
                CHECK((online & (1u << g.scheduler.select_cpu(*g.scheduler.find(pid), g.thread(pid)))) != 0);
            }
        }
        for (smp::CpuId other = 0; other < 4; ++other)
        {
            if ((online & (1u << other)) == 0)
            {
                CHECK(g.length(other) == 0 && !g.scheduler.dequeue_thread(other));
            }
        }
        g.check_consistent();
        // Run a few, then return them; each dequeued thread was queued once.
        for (smp::CpuId other = 0; other < 4; ++other)
        {
            if (g.scheduler.current_tid(other) != 0)
            {
                continue;
            }
            else if (const auto pid = g.dequeue(other))
            {
                CHECK((online & (1u << other)) != 0);
                CHECK(std::find(running_set.begin(), running_set.end(), pid) == running_set.end());
                CHECK(g.scheduler.mark_on_cpu(pid, pid, other));
                running_set.push_back(pid);
            }
        }
        usize queued = 0;
        for (const auto pid : threads)
        {
            queued += g.thread(pid).queued_cpu != no_cpu;
        }
        CHECK(queued + running_set.size() == threads.size());
        // Every other round the running threads leave their CPUs, offline or not.
        if (round % 2 == 1)
        {
            for (const auto pid : running_set)
            {
                CHECK(g.scheduler.clear_on_cpu(pid, pid, g.thread(pid).on_cpu));
            }
            running_set.clear();
        }
    }
    std::printf("hotplug threads=%zu rounds=400\n", threads.size());
}

// Per-thread masks (sched_setaffinity): the effective mask is process & thread,
// and every placement, dequeue, steal and dispatch honors it.
void test_thread_affinity()
{
    Fixture f;
    const auto pid = f.create();
    const auto second = f.create_thread(pid);
    CHECK(second);
    auto &main = f.thread(pid), &other = f.thread(pid, second.value());
    auto& process = *f.scheduler.find(pid);
    CHECK(f.mask(pid) == cpu_affinity_any && f.mask(pid, second.value()) == cpu_affinity_any);
    // A mask with no online CPU the process allows is refused and changes nothing.
    CHECK(f.scheduler.set_cpu_affinity(pid, 0x7));
    CHECK(f.scheduler.set_thread_affinity(process, other, 0x8).code() == StatusCode::invalid_argument);
    CHECK(f.mask(pid, second.value()) == cpu_affinity_any);
    CHECK(f.scheduler.set_thread_affinity(process, other, 0xc));
    CHECK(f.scheduler.effective_affinity(process, other) == 0x4);
    CHECK(f.scheduler.set_thread_affinity(process, main, 0x2));
    CHECK(f.enqueue(pid) == 1 && f.enqueue(pid, second.value()) == 2);
    // Another CPU neither steals nor dispatches a thread its mask excludes.
    CHECK(f.dequeue(0) == 0 && f.dequeue(3) == 0 && f.length(1) == 1 && f.length(2) == 1);
    CHECK(f.scheduler.mark_on_cpu(pid, pid, 0).code() == StatusCode::invalid_argument);
    CHECK(!f.scheduler.activate_thread(pid, second.value(), 1));
    CHECK(f.scheduler.thread_admits(process, main, 1) && !f.scheduler.thread_admits(process, main, 2));
    CHECK(f.dequeue(1) == pid && f.dequeue(2) == pid);
    CHECK(f.scheduler.mark_on_cpu(pid, pid, 1) && f.scheduler.mark_on_cpu(pid, second.value(), 2));
    // Changing the running peer's mask kicks only an excluded CPU, after unlock.
    auto pin = f.scheduler.pin(pid);
    CHECK(pin);
    static ProcessSlot* watched;
    watched = pin.slot();
    static usize kicks;
    const auto online = smp::detail::online.exchange(0xf);
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
    {
        CHECK(cpu == 2 && !watched->task.owned_by_current_cpu());
        CHECK(smp::cpu_record(cpu).ipi_pending.exchange(0) == smp::ipi_kick);
        ++kicks;
    };
    CHECK(f.scheduler.set_thread_affinity(process, other, 0x6) && !kicks);
    CHECK(f.scheduler.set_thread_affinity(process, other, 0x2) && kicks == 1);
    smp::detail::ipi_sender = nullptr;
    smp::detail::online.store(online);
    CHECK(f.scheduler.clear_on_cpu(pid, pid, 1) && f.scheduler.clear_on_cpu(pid, second.value(), 2));
    f.check_consistent();

    // The strand case: a pinned thread's only CPU goes offline while it is
    // queued, blocked or running there. It never waits for that CPU: its
    // mask resets and the break is recorded once, with the CPU it lost.
    Fixture g;
    const auto queued = g.create_pinned(0x4), blocked = g.create_pinned(0x4), running = g.create_pinned(0x4);
    CHECK(g.enqueue(queued) == 2 && g.scheduler.mark_on_cpu(running, running, 2));
    CHECK(g.scheduler.block_process(blocked));
    CHECK(g.scheduler.offline_cpu(2) && g.scheduler.online_cpus() == 0xb);
    CHECK(g.thread(queued).queued_cpu != 2 && g.thread(queued).queued_cpu != no_cpu);
    CHECK(g.mask(queued) == cpu_affinity_any && g.scheduler.affinity_broken() == 1);
    // Still pinned while it is not placed; a direct pick repairs it first.
    CHECK(g.mask(blocked) == 0x4 && g.mask(running) == 0x4);
    CHECK(!g.scheduler.thread_admits(*g.scheduler.find(blocked), g.thread(blocked), 1));
    CHECK(g.scheduler.repair_affinity(*g.scheduler.find(blocked), g.thread(blocked)));
    CHECK(!g.scheduler.repair_affinity(*g.scheduler.find(blocked), g.thread(blocked)));
    CHECK(g.scheduler.thread_admits(*g.scheduler.find(blocked), g.thread(blocked), 1));
    // The running one leaves its CPU and is placed on an online one.
    CHECK(g.scheduler.clear_on_cpu(running, running, 2));
    const auto placed = g.enqueue(running);
    CHECK(placed != 2 && placed < 4 && g.mask(running) == cpu_affinity_any);
    CHECK(g.scheduler.affinity_broken() == 3);
    for (const auto expected : {queued, blocked, running})
    {
        const auto broken = g.scheduler.take_affinity_broken();
        CHECK(broken && broken->pid == expected && broken->cpu == 2);
    }
    CHECK(!g.scheduler.take_affinity_broken());
    // Every queued thread is dequeued once, by an online CPU.
    usize taken = 0;
    for (smp::CpuId cpu : {0, 1, 3})
    {
        while (g.dequeue(cpu))
        {
            ++taken;
        }
    }
    CHECK(taken == 2 && !g.scheduler.dequeue_thread(2));
    g.check_consistent();
    // A thread mask breaks; a process mask that still has an online CPU does not.
    CHECK(g.scheduler.set_cpu_affinity(queued, 0x3));
    CHECK(!g.scheduler.repair_affinity(*g.scheduler.find(queued), g.thread(queued)));

    // The ring keeps the last 16 records; the count keeps every one.
    Fixture h;
    std::vector<ProcessId> many{};
    for (unsigned i = 0; i < 20; ++i)
    {
        many.push_back(h.create_pinned(0x2));
    }
    CHECK(h.scheduler.offline_cpu(1));
    for (const auto pid : many)
    {
        CHECK(h.enqueue(pid) != 1);
    }
    CHECK(h.scheduler.affinity_broken() == 20);
    usize reported = 0;
    while (const auto broken = h.scheduler.take_affinity_broken())
    {
        CHECK(broken->pid == many[4 + reported]);
        ++reported;
    }
    CHECK(reported == 16);
    std::printf("thread affinity strand=3 ring=16 broken=20\n");
}

// Once native userland started, the kernel and preemption ticks place only
// kernel_thread records; native threads are the step's.
void test_kernel_tick()
{
    Fixture f(1, 0x1);
    const auto user = f.scheduler.create_user_process("native", f.context);
    CHECK(user && f.scheduler.set_runnable(user.value()));
    f.scheduler.set_native_userland(true);
    CHECK(f.scheduler.schedule_next_on_cpu(0).status().code() == StatusCode::would_block);
    CHECK(f.thread(user.value()).on_cpu == no_cpu && f.scheduler.current_pid(0) == 0);
    const auto kernel = f.create();
    const auto picked = f.scheduler.schedule_next_on_cpu(0);
    CHECK(picked && picked.value() == kernel && f.scheduler.current_pid(0) == kernel);
    CHECK(f.scheduler.activate(0, 0));
    f.scheduler.set_native_userland(false);
    // Before userland starts, the policy places every record.
    bool user_placed = false;
    for (unsigned round = 0; round < 4 && !user_placed; ++round)
    {
        const auto next = f.scheduler.schedule_next_on_cpu(0);
        CHECK(next);
        user_placed = next.value() == user.value();
        CHECK(f.scheduler.activate(0, 0));
    }
    CHECK(user_placed);
}

// Host threads stand in for CPUs; each owns one queue and steals from the others.
void test_contention()
{
    constexpr usize workers = 4;
    constexpr u64 per_worker = 20000;
    auto queues = std::make_unique<smp::PerCpu<CpuRunQueue<256>, workers>>();
    std::atomic<usize> taken_total{0};
    std::array<std::vector<ThreadRef>, workers> taken{};
    std::array<std::thread, workers> threads{};
    for (usize worker = 0; worker < workers; ++worker)
    {
        threads[worker] = std::thread(
            [&, worker]
            {
                auto& own = queues->get(static_cast<smp::CpuId>(worker));
                u64 next = 0;
                while (taken_total.load(std::memory_order_acquire) < workers * per_worker)
                {
                    for (usize burst = 0; burst < 2 && next < per_worker; ++burst)
                    {
                        if (own.push({worker + 1, next + 1}))
                        {
                            ++next;
                        }
                    }
                    auto ref = own.pop();
                    for (usize victim = 1; !ref && victim < workers; ++victim)
                    {
                        ref = queues->get(static_cast<smp::CpuId>((worker + victim) % workers))
                                  .try_take_first(AnyThreadRef{});
                    }
                    if (ref)
                    {
                        taken[worker].push_back(*ref);
                        taken_total.fetch_add(1, std::memory_order_acq_rel);
                    }
                }
            }
        );
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    std::vector<ThreadRef> all{};
    usize stolen = 0;
    for (usize worker = 0; worker < workers; ++worker)
    {
        for (const auto ref : taken[worker])
        {
            stolen += ref.pid != worker + 1;
        }
        all.insert(all.end(), taken[worker].begin(), taken[worker].end());
    }
    CHECK(all.size() == workers * per_worker);
    std::sort(
        all.begin(),
        all.end(),
        [](ThreadRef left, ThreadRef right)
        { return left.pid != right.pid ? left.pid < right.pid : left.tid < right.tid; }
    );
    usize exact = 0;
    for (usize index = 0; index < all.size(); ++index)
    {
        exact += all[index] == (ThreadRef{index / per_worker + 1, index % per_worker + 1});
    }
    CHECK(exact == workers * per_worker);
    for (usize worker = 0; worker < workers; ++worker)
    {
        CHECK(queues->get(static_cast<smp::CpuId>(worker)).empty());
    }
    std::printf("contention refs=%zu stolen=%zu\n", all.size(), stolen);
}

// CPU time shared by time (run_queue.hpp). A discrete-event model: each CPU
// runs what the scheduler picks for as long as that thread's program says
// (a trap or the 10 ms tick ends the turn), on one accounting clock.
u64 model_now;
constexpr u64 us = 1'000, ms = 1'000'000;

struct TimeModel
{
    struct Turn
    {
        u64 run{};
        u64 sleep{}; // Then blocks for so long; 0: stays runnable.
    };

    struct Program
    {
        ProcessId pid{};
        std::function<Turn()> next{};
        u64 used{}, last{}, gap{}, wake{};
        WaitTicket wait{};
    };

    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};
    usize cpus;
    std::vector<Program> programs{};

    struct Running
    {
        Program* program{};
        Turn turn{};
        u64 until{};
    };

    std::array<Running, smp::max_cpus> running{};

    explicit TimeModel(usize count)
        : cpus(count)
    {
        model_now = ms;
        programs.reserve(64);
        CHECK(scheduler.configure_cpus(cpus) && scheduler.set_online_cpus((1u << cpus) - 1));
        scheduler.set_native_userland(true);
        scheduler.set_accounting_clock([]() noexcept -> u64 { return model_now; });
    }

    Program& add(std::function<Turn()> next)
    {
        const smp::ScopedHostedCpu cpu{0};
        auto pid = scheduler.create_user_process("timed", context);
        CHECK(pid);
        scheduler.find_thread(pid.value(), pid.value())->native_active = true;
        CHECK(scheduler.set_runnable(pid.value()));
        programs.push_back({.pid = pid.value(), .next = std::move(next), .last = model_now});
        return programs.back();
    }

    // Runs until `end` or until `done` holds after a turn.
    void run(u64 end, const std::function<bool()>& done = [] { return false; })
    {
        while (model_now < end && !done())
        {
            u64 at = end;
            for (usize cpu = 0; cpu < cpus; ++cpu)
            {
                const smp::ScopedHostedCpu bound{static_cast<smp::CpuId>(cpu)};
                auto& slot = running[cpu];
                if (slot.program && slot.until <= model_now)
                {
                    auto& program = *slot.program;
                    if (slot.turn.sleep)
                    {
                        auto wait = scheduler.register_current_wait(ThreadWaitReason::deadline, 1);
                        CHECK(wait);
                        program.wait = wait.value();
                        program.wake = model_now + slot.turn.sleep;
                    }
                    scheduler.put_prev(static_cast<smp::CpuId>(cpu));
                    program.used += slot.turn.run;
                    program.last = model_now;
                    slot = {};
                }
            }
            for (auto& program : programs)
            {
                if (program.wake && program.wake <= model_now)
                {
                    const smp::ScopedHostedCpu bound{0};
                    program.wake = 0;
                    program.last = model_now;
                    CHECK(scheduler.complete_wait(program.wait, WaitCompletion::timeout));
                }
            }
            for (usize cpu = 0; cpu < cpus; ++cpu)
            {
                const smp::ScopedHostedCpu bound{static_cast<smp::CpuId>(cpu)};
                auto& slot = running[cpu];
                if (!slot.program)
                {
                    if (const auto picked = scheduler.pick(static_cast<smp::CpuId>(cpu)))
                    {
                        for (auto& program : programs)
                        {
                            if (program.pid == picked->ref.pid)
                            {
                                program.gap = std::max(program.gap, model_now - program.last);
                                const auto turn = program.next();
                                slot = {&program, turn, model_now + turn.run};
                            }
                        }
                    }
                }
                if (slot.program)
                {
                    at = std::min(at, slot.until);
                }
            }
            for (const auto& program : programs)
            {
                if (program.wake)
                {
                    at = std::min(at, program.wake);
                }
            }
            CHECK(at > model_now || at == end);
            model_now = at;
        }
    }
};

void test_turn_limits()
{
    const smp::ScopedHostedCpu cpu{0};
    const auto work = [] { return TimeModel::Turn{us, 0}; };
    for (const auto cpus : {1u, 2u, 4u, 8u})
    {
        TimeModel model(cpus);
        auto& s = model.scheduler;
        for (usize i = 0; i < 2 * cpus; ++i)
        {
            model.add(work);
        }
        for (usize round = 0; round < 8; ++round)
        {
            for (smp::CpuId id = 0; id < cpus; ++id)
            {
                const smp::ScopedHostedCpu bound{id};
                smp::return_work[id].begin();
                const auto picked = s.pick(id);
                CHECK(picked && picked->ref.pid == model.programs[id + (round % 2) * cpus].pid);
                auto& t = *s.current_thread();
                u64 deadline = model_now + fair_granule_ns;
                CHECK(s.limit_turn(id, t, model_now, deadline) && deadline == model_now + contested_turn_ns);
                deadline = model_now + us;
                CHECK(s.limit_turn(id, t, model_now, deadline) && deadline == model_now + us);
            }
            model_now += contested_turn_ns;
            for (smp::CpuId id = 0; id < cpus; ++id)
            {
                const smp::ScopedHostedCpu bound{id};
                s.put_prev(id);
            }
        }
        for (auto& p : model.programs)
        {
            CHECK(s.find(p.pid)->leader().cpu_ns == 4 * contested_turn_ns);
        }
    }

    // An older FIFO entry can win the pick ahead of a credited sleeper.
    for (u64 sleep : {contested_turn_ns - 1, contested_turn_ns, 10 * ms})
    {
        TimeModel model(1);
        auto& s = model.scheduler;
        const auto sleeper = model.add(work).pid;
        const auto hog = model.add(work).pid;
        CHECK(s.pick(0)->ref.pid == sleeper);
        const auto wait = s.register_current_wait(ThreadWaitReason::pipe_read, 7);
        CHECK(wait);
        s.put_prev(0);
        model_now += sleep;
        CHECK(s.complete_wait(wait.value(), WaitCompletion::ready));
        smp::return_work[0].begin();
        const auto first = s.pick(0);
        CHECK(first && first->ref.pid == (sleep > fair_granule_ns ? sleeper : hog));
        if (first->ref.pid == hog)
        {
            u64 deadline = model_now + fair_granule_ns;
            const bool repeat = s.limit_turn(0, *s.current_thread(), model_now, deadline);
            CHECK(repeat == (sleep < contested_turn_ns));
            model_now += repeat ? contested_turn_ns : us;
            s.put_prev(0);
            CHECK(s.pick(0)->ref.pid == sleeper);
        }
        s.put_prev(0);
    }

    // No syscalls between timer interrupts. The sleeper waits at most a tick.
    TimeModel model(1);
    auto& sleeper = model.add([] { return TimeModel::Turn{100 * us, 11 * ms}; });
    auto& hog = model.add([] { return TimeModel::Turn{10 * ms, 0}; });
    model.run(model_now + 1000 * ms);
    CHECK(sleeper.used >= 4 * ms && sleeper.gap <= 10 * ms && hog.used >= 980 * ms);
}

void test_turn_migration()
{
    const smp::ScopedHostedCpu boot{0};
    TimeModel model(2);
    const auto work = [] { return TimeModel::Turn{us, 0}; };
    auto& s = model.scheduler;
    const auto runner = model.add(work).pid;
    const auto sleeper = model.add(work).pid;
    CHECK(s.pick(0)->ref.pid == runner);
    WaitTicket ticket;
    {
        const smp::ScopedHostedCpu other{1};
        CHECK(s.pick(1)->ref.pid == sleeper);
        const auto wait = s.register_current_wait(ThreadWaitReason::pipe_read, 1);
        CHECK(wait);
        ticket = wait.value();
        s.put_prev(1);
    }
    u64 deadline = model_now + fair_granule_ns;
    CHECK(s.limit_turn(0, *s.current_thread(), model_now, deadline) && deadline == model_now + fair_granule_ns);
    model_now += ms;
    smp::return_work[0].begin();
    smp::return_work[1].begin();
    CHECK(s.complete_wait(ticket, WaitCompletion::ready));
    CHECK(smp::return_work[0].pending() && smp::return_work[1].pending());
    CHECK(s.limit_turn(0, *s.current_thread(), model_now, deadline) && deadline == model_now + contested_turn_ns);
    CHECK(s.set_cpu_affinity(sleeper, 2));
    deadline = model_now + fair_granule_ns;
    CHECK(s.limit_turn(0, *s.current_thread(), model_now, deadline) && deadline == model_now + fair_granule_ns);
    CHECK(s.set_cpu_affinity(sleeper, 3));
    CHECK(s.set_cpu_affinity(runner, 2));
    s.put_prev(0);
    CHECK(s.pick(0)->ref.pid == sleeper && s.current_thread()->fair_lag_ns == -static_cast<i64>(ms));
    s.put_prev(0);
    const smp::ScopedHostedCpu other{1};
    CHECK(s.pick(1)->ref.pid == runner);
    smp::return_work[1].begin();
    CHECK(!s.set_cpu_affinity(runner, 0) && !s.set_priority(runner, scheduler_max_priority + 1));
    CHECK(!smp::return_work[1].pending());
    CHECK(s.set_priority(runner, 1) && smp::return_work[1].pending());
    smp::return_work[1].begin();
    CHECK(s.set_cpu_affinity(runner, 1) && smp::return_work[1].pending());
    s.put_prev(1);
    CHECK(s.run_queue(1).empty() && s.run_queue(0).size() == 2);
}

void test_turn_shares()
{
    const smp::ScopedHostedCpu cpu{0};
    constexpr std::array<i8, 3> levels{-3, 0, 3};
    for (const bool compute : {false, true})
    {
        std::array<u64, 3> reference{};
        for (const bool batch : {false, true})
        {
            TimeModel model(1);
            auto& s = model.scheduler;
            for (auto nice : levels)
            {
                auto& p = model.add([] { return TimeModel::Turn{5 * us, 0}; });
                s.find(p.pid)->leader().nice = nice;
            }
            const auto end = model_now + 1000 * ms;
            while (model_now < end)
            {
                const auto picked = s.pick(0);
                CHECK(picked);
                auto& t = *s.current_thread();
                auto& p = model.programs[static_cast<usize>(t.nice + 3) / 3];
                CHECK(p.pid == picked->ref.pid);
                p.gap = std::max(p.gap, model_now - p.last);
                u64 deadline = model_now + fair_granule_ns;
                const auto call = p.next().run;
                const auto ran = compute && !t.nice                                 ? 10 * ms
                                 : batch && s.limit_turn(0, t, model_now, deadline) ? deadline - model_now
                                                                                    : call;
                model_now += std::min(ran, end - model_now);
                p.last = model_now;
                s.put_prev(0);
            }
            u64 total{};
            for (usize i = 0; i < levels.size(); ++i)
            {
                auto& p = model.programs[i];
                const auto used = s.find(p.pid)->leader().cpu_ns;
                total += used;
                CHECK(used > 100 * ms && p.gap <= 40 * ms);
                if (!batch)
                {
                    reference[i] = used;
                }
                const auto delta = reference[i] > used ? reference[i] - used : used - reference[i];
                std::printf(
                    "compute=%u batch=%u nice=%d used_us=%zu gap_us=%zu\n",
                    compute,
                    batch,
                    levels[i],
                    usize(used / us),
                    usize(p.gap / us)
                );
                CHECK(delta <= (compute ? 12 : 3) * ms);
            }
            CHECK(total == 1000 * ms && s.cpu_slot(0).times.read().busy_ns == total);
            CHECK(reference[0] > reference[1] && reference[1] > reference[2]);
        }
    }
}

void test_ipc_handoff()
{
    const smp::ScopedHostedCpu cpu{0};
    for (auto reason :
         {ThreadWaitReason::pipe_read,
          ThreadWaitReason::pipe_write,
          ThreadWaitReason::tcp_stream,
          ThreadWaitReason::udp_receive})
    {
        for (bool park : {true, false})
        {
            TimeModel model(1);
            const auto work = [] { return TimeModel::Turn{us, 0}; };
            const auto reader = model.add(work).pid;
            const auto writer = model.add(work).pid;
            const auto other = model.add(work).pid;
            auto& s = model.scheduler;
            CHECK(s.pick(0)->ref.pid == reader);
            const auto wait = s.register_current_wait(reason, 7);
            CHECK(wait);
            s.put_prev(0);
            CHECK(s.pick(0)->ref.pid == writer);
            CHECK(s.complete_wait(wait.value(), WaitCompletion::ready));
            CHECK(!park || s.register_current_wait(ThreadWaitReason::pipe_read, 8));
            s.put_prev(0);
            CHECK(s.pick(0)->ref.pid == (park ? reader : other));
            s.put_prev(0);
        }
    }
    ActiveRunQueue<4, SchedulerQueueLock> queue;
    std::array<RunTree::Node, 3> nodes{};
    CHECK(queue.push(nodes[0], {0, 1}) && queue.push(nodes[1], {1, 2}, fair_granule_ns + 1, false, true));
    CHECK(queue.pop(nullptr, 0, 0, true)->tid == 1);
    CHECK(queue.remove(nodes[1], {1, 2}));
    CHECK(queue.push(nodes[0], {0, 1}) && queue.push(nodes[1], {1, 2}, 0, false, true));
    CHECK(queue.pop(nullptr, 0, 0, true)->tid == 2);
    CHECK(queue.push(nodes[2], {2, 3}, 0, false, true));
    CHECK(queue.pop(nullptr, 0, 0, true)->tid == 1);
    CHECK(queue.pop()->tid == 3 && queue.empty());
}

// A woken thread leaves a busy last CPU for an idle one it may use. A thread
// that ends its slice, an IPC handoff and a second wake do not take that CPU.
void test_woken_placement()
{
    TimeModel model(4);
    auto& s = model.scheduler;
    const auto work = [] { return TimeModel::Turn{us, 0}; };
    // Runs a new thread on CPU 1, where nothing else is queued.
    const auto start = [&]
    {
        const auto pid = model.add(work).pid;
        CHECK(s.set_cpu_affinity(pid, 0x2));
        const smp::ScopedHostedCpu cpu{1};
        CHECK(s.pick(1)->ref.pid == pid);
        return pid;
    };
    const auto park = [&](ThreadWaitReason reason, u16 affinity)
    {
        const auto pid = start();
        const smp::ScopedHostedCpu cpu{1};
        const auto wait = s.register_current_wait(reason, 7);
        CHECK(wait);
        s.put_prev(1);
        CHECK(s.set_cpu_affinity(pid, affinity));
        return wait.value();
    };
    const auto idle = [&](smp::CpuId cpu)
    {
        const smp::ScopedHostedCpu bound{cpu};
        CHECK(s.enter_idle(cpu) == Scheduler::IdleCheck::halt);
    };
    const auto wake = [&](WaitTicket wait)
    {
        const smp::ScopedHostedCpu cpu{1};
        CHECK(s.complete_wait(wait, WaitCompletion::ready));
        return s.find_thread(wait.owner, wait.thread)->queued_cpu;
    };
    const auto first = park(ThreadWaitReason::deadline, 0xf);
    const auto confined = park(ThreadWaitReason::deadline, 0x3);
    const auto second = park(ThreadWaitReason::deadline, 0xf);
    const auto third = park(ThreadWaitReason::deadline, 0xf);
    const auto reader = park(ThreadWaitReason::pipe_read, 0xf);
    const auto home = park(ThreadWaitReason::deadline, 0xf);
    idle(1);
    CHECK(wake(home) == 1);
    {
        const smp::ScopedHostedCpu cpu{1};
        CHECK(s.pick(1)->ref.pid == home.owner);
        s.leave_idle(1);
    }
    idle(2);
    idle(3);
    CHECK(wake(reader) == 1);
    CHECK(wake(confined) == 1);
    CHECK(wake(first) == 2);
    CHECK(wake(second) == 3);
    CHECK(wake(third) == 1);
    {
        const smp::ScopedHostedCpu cpu{2};
        CHECK(s.pick(2)->ref.pid == first.owner);
        s.put_prev(2);
        CHECK(s.pick(2)->ref.pid == first.owner);
        s.leave_idle(2);
        s.put_prev(2);
        CHECK(s.find_thread(first.owner, first.thread)->queued_cpu == 2);
    }
    {
        const smp::ScopedHostedCpu cpu{3};
        CHECK(s.pick(3)->ref.pid == second.owner);
        CHECK(s.register_current_wait(ThreadWaitReason::deadline, 7));
        s.put_prev(3);
        // The other queues hold entries, but its flag is published.
        static_cast<void>(s.enter_idle(3));
        CHECK(s.cpu_idle(3));
    }
    {
        const smp::ScopedHostedCpu cpu{1};
        s.put_prev(1);
        CHECK(s.find_thread(home.owner, home.thread)->queued_cpu == 1);
    }
}

void test_refill_turn()
{
    const smp::ScopedHostedCpu cpu{0};
    TimeModel model(1);
    const auto work = [] { return TimeModel::Turn{us, 0}; };
    const auto first = model.add(work).pid;
    const auto writer = model.add(work).pid;
    auto picked = model.scheduler.pick(0);
    CHECK(picked && picked->ref.pid == first);
    model.scheduler.put_prev(0);
    picked = model.scheduler.pick(0);
    CHECK(picked && picked->ref.pid == writer);
    // Queued behind the other program with a refill due.
    audio::refill_tid.store(static_cast<u32>(writer));
    model.scheduler.put_prev(0);
    picked = model.scheduler.pick(0);
    CHECK(picked && picked->ref.pid == writer && !audio::refill_tid.load());
    model.scheduler.put_prev(0);
    picked = model.scheduler.pick(0);
    CHECK(picked && picked->ref.pid == first);
    model.scheduler.put_prev(0);

    ActiveRunQueue<4, SchedulerQueueLock> queue;
    std::array<RunTree::Node, 3> nodes{};
    CHECK(queue.push(nodes[0], {0, 1}) && queue.push(nodes[1], {1, 2}, fair_granule_ns + 1, true));
    CHECK(queue.pop(nullptr, 0, 2)->tid == 1); // Fairness comes first.
    CHECK(queue.push(nodes[0], {0, 1}, fair_granule_ns + 1) && queue.push(nodes[2], {2, 3}, fair_granule_ns + 1, true));
    CHECK(queue.pop(nullptr, 0, 2)->tid == 2 && queue.pop(nullptr, 0, 3)->tid == 3);
    CHECK(queue.pop(nullptr, 0, 3)->tid == 1 && queue.empty());
    CHECK(queue.push(nodes[0], {0, 1}) && queue.push(nodes[1], {1, 2}, 0, true) && queue.remove(nodes[1], {1, 2}));
    CHECK(queue.pop(nullptr, 0, 2)->tid == 1 && queue.empty());
}

void test_time_fairness(usize cpus)
{
    using Turn = TimeModel::Turn;
    const auto hog = [] { return Turn{10 * ms, 0}; };
    {
        // A program that starts with 1000 short system calls and faults
        // beside as many programs that only compute as there are CPUs. With
        // turns instead of time it waits a tick for each call: 10 s.
        TimeModel model(cpus);
        for (usize i = 0; i < cpus; ++i)
        {
            model.add(hog);
        }
        usize calls = 0;
        auto& starter = model.add(
            [&]
            {
                ++calls;
                return Turn{10 * us, 0};
            }
        );
        model.run(60'000 * ms, [&] { return calls > 1000; });
        CHECK(calls > 1000 && model_now < 60 * ms && starter.gap <= 21 * ms);
    }
    {
        // The same with programs that spin on system calls: turns alternate.
        TimeModel model(cpus);
        for (usize i = 0; i < 2 * cpus; ++i)
        {
            model.add([] { return Turn{2 * us, 0}; });
        }
        usize calls = 0;
        auto& starter = model.add(
            [&]
            {
                ++calls;
                return Turn{10 * us, 0};
            }
        );
        model.run(60'000 * ms, [&] { return calls > 1000; });
        CHECK(calls > 1000 && model_now < 60 * ms && starter.gap <= 5 * ms);
    }
    {
        // A spinner on system calls, one that computes and one whose calls
        // hold the CPU for 100 ms (journal commits on a slow disk) get equal
        // shares, and none waits longer than the others' debts allow.
        TimeModel model(cpus);
        for (usize i = 0; i < cpus; ++i)
        {
            model.add([] { return Turn{5 * us, 0}; });
            model.add(hog);
            model.add([] { return Turn{100 * ms, 0}; });
        }
        const auto start = model_now;
        model.run(start + 30'000 * ms);
        for (const auto& program : model.programs)
        {
            CHECK(program.used > 8'000 * ms && program.used < 12'000 * ms && program.gap <= 600 * ms);
        }
    }
    {
        // Threads that sleep and wake together ask for all the CPU time and
        // more; their wakes never hold back one that only computes.
        TimeModel model(cpus);
        for (usize i = 0; i < 12 * cpus; ++i)
        {
            model.add([] { return Turn{1 * ms, 9 * ms}; });
        }
        auto& computes = model.add(hog);
        const auto start = model_now;
        model.run(start + 10'000 * ms);
        CHECK(computes.used > 400 * ms && computes.gap <= 500 * ms);
    }
    {
        // A thread that wakes after a long sleep runs at the next trap or
        // tick, and its sleep is no store of time: it cannot then keep others
        // waiting.
        TimeModel model(cpus);
        for (usize i = 0; i < 2 * cpus; ++i)
        {
            model.add(hog);
        }
        bool slept = false;
        auto& sleeper = model.add(
            [&]
            {
                if (slept)
                {
                    return Turn{10 * us, 0};
                }
                slept = true;
                return Turn{1 * ms, 5'000 * ms};
            }
        );
        model.run(model_now + 5'500 * ms);
        for (const auto& program : model.programs)
        {
            CHECK(program.gap <= (&program == &sleeper ? 41 * ms : 60 * ms));
        }
    }
}

static void active_model()
{
    static_assert(sizeof(SchedulerRunQueue) < 256);
    SchedulerRunQueue queue;
    constexpr usize capacity = 400;
    std::array<RunTree::Node, capacity> nodes{};
    std::vector<u32> fifo;
    std::array<i64, capacity> position{};
    u32 seed = 2027;
    auto random = [&] { return seed = seed * 1664525 + 1013904223; };
    i64 clock = 0;
    for (usize i = 0; i < 50000; ++i)
    {
        const u32 index = random() % capacity;
        if (!nodes[index].height)
        {
            const i64 lag = static_cast<i64>(random() % 25000000) - 5000000;
            CHECK(queue.push(nodes[index], {index, index + 1}, lag));
            position[index] = clock + lag;
            fifo.push_back(index);
        }
        else if (random() % 3 == 0)
        {
            CHECK(queue.remove(nodes[index], {index, index + 1}));
            fifo.erase(std::find(fifo.begin(), fifo.end(), index));
        }
        else
        {
            auto min = position
                [*std::min_element(fifo.begin(), fifo.end(), [&](u32 a, u32 b) { return position[a] < position[b]; })];
            auto it =
                std::find_if(fifo.begin(), fifo.end(), [&](u32 k) { return position[k] <= min + fair_granule_ns; });
            auto entry = queue.pop();
            CHECK(entry && entry->index == *it);
            clock = std::max(clock, position[*it]);
            fifo.erase(it);
        }
        CHECK(queue.size() == fifo.size());
    }
    DeadlineTree deadlines;
    std::array<DeadlineTree::Node, capacity> timers{};
    for (u32 i = 0; i < capacity; ++i)
    {
        deadlines.set(timers[i], {i}, 0);
    }
    for (u32 round = 0; round < 3; ++round)
    {
        for (u32 i = 0; i < capacity; ++i)
        {
            auto* due = deadlines.first(0);
            CHECK(due && due->value.key == i && deadlines.remove(*due));
        }
        for (u32 i = 0; i < capacity; ++i)
        {
            deadlines.set(timers[i], {i}, 0);
        }
    }

    // Moving a deadline keeps its FIFO position. Reinsertion moves it to the end.
    std::array<u64, capacity> due{};
    fifo.clear();
    for (u32 i = 0; i < capacity; ++i)
    {
        fifo.push_back(i);
    }
    for (usize turn = 0; turn < 50000; ++turn)
    {
        const auto i = static_cast<u32>((random() >> 8) % capacity);
        auto it = std::find(fifo.begin(), fifo.end(), i);
        if ((random() >> 12) % 3 == 0)
        {
            CHECK(deadlines.remove(timers[i]) == (it != fifo.end()));
            if (it != fifo.end())
            {
                fifo.erase(it);
            }
        }
        else
        {
            if (it == fifo.end())
            {
                fifo.push_back(i);
            }
            due[i] = (random() >> 16) % 97;
            deadlines.set(timers[i], {i}, due[i]);
        }
        CHECK(deadlines.size() == fifo.size());
        const auto next = std::min_element(fifo.begin(), fifo.end(), [&](auto a, auto b) { return due[a] < due[b]; });
        if (next == fifo.end())
        {
            CHECK(!deadlines.first(~u64{}));
        }
        else
        {
            CHECK(deadlines.root()->minimum == due[*next]);
            CHECK(deadlines.first(due[*next]) == &timers[*next]);
            if (due[*next])
            {
                CHECK(!deadlines.first(due[*next] - 1));
            }
        }
    }
}

int main()
{
    active_model();
    test_queue_fifo_overflow_and_removal();
    test_turn_limits();
    test_turn_migration();
    test_turn_shares();
    test_ipc_handoff();
    test_woken_placement();
    test_online_mask();
    test_placement();
    test_stealing();
    test_stale_entries();
    test_exit_and_erase_clean_queues();
    test_mark_on_cpu();
    test_two_threads_one_process();
    test_stopped_processes();
    test_hotplug();
    test_thread_affinity();
    test_kernel_tick();
    test_contention();
    test_refill_turn();
    test_time_fairness(1);
    test_time_fairness(2);
    std::printf("OK_RUN_QUEUES scope=model checks=%zu model_cpus=8 host_threads=4 guest=0 hardware_smp=0\n", checks);
}
