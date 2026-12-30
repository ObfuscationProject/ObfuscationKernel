// Host-thread models of the group transitions (spec 4.7-4.9 and 4.12) on the
// real task, task table, run queue and kernel locks (OK_HOSTED_LOCK_MODEL):
// quiesce_group with siblings in user mode while the claimer holds the big
// kernel lock, the exec-failure thaw, exit beats exec, a second exec, a kill
// of an all-parked process, SIGCONT with a pending probe, fork against a
// group kill and stop/continue against wakes; and the WP6 step: the frozen
// check at the dispatch acquire of siblings whose step runs without the
// kernel lock, and the housekeeping turn's exclusion. Host threads stand in for
// CPUs; no AP starts, no IPI is sent and no guest runs (scope=model).
#include "../../src/user/runtime/step_lock.hpp"
#include "../../src/user/runtime/timer_owner.hpp"
#include "../../src/user/signals/child_exit_lifecycle.hpp"
#include "../../src/user/signals/process_pending.hpp"
#include "ok/abi/linux_native.hpp"
#include "ok/sched/group_quiesce.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/process_work.hpp"
#include "ok/smp/rcu.hpp"
#include "ok/time/interval_timer.hpp"
#include "race_coverage.hpp"
#include "rcu_trap.hpp"

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if !defined(OK_HOSTED_LOCK_MODEL)
#error "the group transition models need the real spin locks"
#endif

using namespace ok;
using namespace ok::sched;

namespace
{
std::atomic<usize> checks{};
#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        checks.fetch_add(1, std::memory_order_relaxed);                                                                \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

constexpr usize cpus = 4;
using Outcome = SchedulerState::ClaimOutcome;

struct Fixture
{
    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};

    Fixture()
    {
        CHECK(scheduler.configure_cpus(cpus));
        CHECK(scheduler.set_online_cpus((1u << cpus) - 1));
        scheduler.set_native_userland(true);
    }

    ProcessId process()
    {
        auto pid = scheduler.create_user_process("group", context);
        CHECK(pid);
        thread(pid.value()).native_active = true;
        CHECK(scheduler.set_runnable(pid.value()));
        return pid.value();
    }

    ThreadId add_thread(ProcessId pid)
    {
        auto tid = scheduler.create_thread_prepared(
            pid,
            context,
            [](ThreadControlBlock& created)
            {
                created.native_active = true;
                return Status::success();
            }
        );
        CHECK(tid);
        return tid.value();
    }

    ThreadControlBlock& thread(ProcessId pid, ThreadId tid = 0)
    {
        auto* found = scheduler.find_thread(pid, tid ? tid : pid);
        CHECK(found);
        return *found;
    }

    usize entries(ProcessId pid, ThreadId tid) const
    {
        usize count = 0;
        for (smp::CpuId cpu = 0; cpu < cpus; ++cpu)
        {
            count += scheduler.queued_on(cpu, {pid, tid});
        }
        return count;
    }

    // Picks on `cpu` until `tid` of `pid` runs there (other entries go back).
    void run(smp::CpuId cpu, ProcessId pid, ThreadId tid)
    {
        const smp::ScopedHostedCpu hosted{cpu};
        for (usize attempt = 0; attempt < 64; ++attempt)
        {
            const auto picked = scheduler.pick(cpu);
            if (picked && picked->ref == (ThreadRef{pid, tid}))
            {
                return;
            }
            if (picked)
            {
                scheduler.put_prev(cpu);
            }
        }
        CHECK(!"thread not picked");
    }

    // Parks the thread `cpu` runs in a wait and returns its ticket.
    WaitTicket park(smp::CpuId cpu, ThreadWaitReason reason, u64 key)
    {
        const smp::ScopedHostedCpu hosted{cpu};
        auto ticket = scheduler.register_current_wait(reason, key);
        CHECK(ticket);
        scheduler.put_prev(cpu);
        return ticket.value();
    }
};

void expect_clean_checks()
{
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        CHECK(smp::lock_violation_count(cpu) == 0);
    }
    CHECK(smp::check_total(smp::KernelCheck::queue) == 0);
    CHECK(smp::check_total(smp::KernelCheck::pin) == 0);
    CHECK(smp::check_total(smp::KernelCheck::audit_repairs) == 0);
    CHECK(smp::check_total(smp::KernelCheck::quiesce_timeouts) == 0);
    CHECK(smp::check_total(smp::KernelCheck::class_rule) == 0);
}

// The model's side of quiesce_group: the real kernel lock, a yield for the
// interrupt service, the host clock. Counts the waits that released the lock.
struct ModelHost
{
    std::atomic<usize>* released{};

    bool kernel_lock_held() const
    {
        return smp::kernel_lock.owned_by_current_cpu();
    }

    void release_kernel_lock()
    {
        if (released)
        {
            released->fetch_add(1, std::memory_order_relaxed);
        }
        smp::bkl_unlock();
    }

    void retake_kernel_lock()
    {
        smp::bkl_lock();
    }

    void serve()
    {
        std::this_thread::yield();
    }

    u64 now_ns() const
    {
        return static_cast<u64>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                .count()
        );
    }
};

static_assert(QuiesceHost<ModelHost>);

#if defined(OK_LOCK_DEBUG)
void reader_discipline()
{
    Fixture f;
    const auto pid = f.process();
    f.run(0, pid, pid);
    const auto sibling = f.add_thread(pid);
    f.run(1, pid, sibling);

    struct Host : ModelHost
    {
        Scheduler* scheduler{};

        void serve()
        {
            smp::ScopedHostedCpu other(1);
            scheduler->put_prev(1);
        }
    } host;

    host.scheduler = &f.scheduler;
    smp::RcuReadGuard outer, inner;
    CHECK(f.scheduler.register_current_wait(ThreadWaitReason::pipe_read, 1).status().code() == StatusCode::denied);
    expect_trap([&] { wait_group_quiesced(f.scheduler, pid, pid, host); });
    expect_trap([&] { f.scheduler.settle_park(0, WaitClass::none, false); });
    expect_trap([&] { f.scheduler.put_prev(0); });
    CHECK(!f.scheduler.pick(0));
    const auto local = smp::rcu_diagnostics(0);
    CHECK(local.counts[static_cast<usize>(smp::RcuCheck::block)] == 1);
    CHECK(local.counts[static_cast<usize>(smp::RcuCheck::transition)] == 1);
    CHECK(std::string_view(local.first_site) == "register_current_wait");
}
#endif

// The signal gate does not exclude a pick on another CPU.
void native_adoption_versus_pick()
{
    using namespace user::native;
    using Life = ChildExitLifecycle<abi::linux_user::configured_native_profile()>;

    struct Owner
    {
        ProcessId pid{};
        u64 epoch{1};
        ProcessPendingSignals<Life::Actions::max_signal, 32> shared{};
        ChildExitLineage lineage{};
    };

    Fixture f;
    auto& s = f.scheduler;
    f.context.mode = arch::PrivilegeMode::user;
    auto init = s.create_init_process(f.context);
    CHECK(init);
    f.thread(init.value()).native_active = true;
    CHECK(s.set_cpu_affinity(init.value(), 2));
    CHECK(s.set_runnable(init.value()));
    const auto parent = f.process();
    CHECK(s.activate(parent));
    CHECK(s.set_cpu_affinity(parent, 2));
    const auto child = s.fork_process(parent);
    CHECK(child);
    f.thread(child.value()).native_active = true;
    std::array<Owner, 3> owners{};
    owners[0].pid = init.value();
    owners[1].pid = parent;
    owners[2].pid = child.value();
    owners[2].lineage = {parent, 1, parent, {}};
    for (auto& owner : owners)
    {
        CHECK(owner.shared.reset({owner.pid, owner.pid, owner.epoch}));
    }
    auto lookup = [&](ProcessId id) -> Owner*
    {
        for (auto& owner : owners)
        {
            if (owner.pid == id)
            {
                return &owner;
            }
        }
        return nullptr;
    };
    std::atomic<unsigned> picks{};
    std::atomic<bool> done{};
    std::thread runner(
        [&]
        {
            const smp::ScopedHostedCpu hosted{1};
            while (!done.load(std::memory_order_relaxed))
            {
                if (auto pick = s.pick(1))
                {
                    picks.fetch_or(pick->ref.pid == child.value() ? 1u : 2u, std::memory_order_relaxed);
                    s.put_prev(1);
                }
            }
        }
    );
    for (unsigned i = 0; picks.load(std::memory_order_relaxed) != 3; ++i)
    {
        CHECK(i < 1000000);
        std::this_thread::yield();
    }
    Life::Adoption adoption{};
    for (unsigned i = 0; i < 128; ++i)
    {
        CHECK(Life::prepare_adoption(s, parent, lookup, adoption));
        CHECK(adoption.to_tid == init.value() && adoption.live_children.size() == 1);
    }
    CHECK(s.reparent_children(parent, init.value()));
    CHECK(Life::commit_adoption(s, adoption, lookup));
    CHECK(s.process_group_orphaned(parent));
    done.store(true, std::memory_order_relaxed);
    runner.join();
    CHECK(owners[2].lineage.parent_tid == init.value());
    expect_clean_checks();
}

// CPU 1 keeps changing its own binding while CPU 0 collects unrelated children.
void exit_versus_remote_dispatch()
{
    Fixture f;
    auto& s = f.scheduler;
    const auto parent = s.create_process("parent", f.context);
    CHECK(parent && s.set_runnable(parent.value()) && s.activate(parent.value()));
    const auto other = f.process();
    std::atomic<bool> done{}, ran{};
    std::thread runner(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            do
            {
                const auto pick = s.pick(1);
                CHECK(pick && pick->ref.pid == other);
                ran.store(true, std::memory_order_relaxed);
                s.put_prev(1);
            } while (!done.load(std::memory_order_relaxed));
        }
    );
    while (!ran.load(std::memory_order_relaxed))
    {
        std::this_thread::yield();
    }
    for (unsigned i = 0; i < 128; ++i)
    {
        const auto child = s.fork_process(parent.value());
        CHECK(child && s.exit_process(child.value(), 0));
        if (i % 2)
        {
            CHECK(s.detach_completed_child_to_reaper(parent.value(), child.value()));
            CHECK(s.reap_process(child.value()));
        }
        else
        {
            CHECK(s.wait_process(parent.value(), child.value()));
        }
    }
    done.store(true, std::memory_order_relaxed);
    runner.join();
    CHECK(s.current_pid() == parent.value() && f.entries(other, other) == 1);
    expect_clean_checks();
}

// Getters hold the table while the group or its nonleader retires under task.
void lineage_versus_retirement()
{
    Fixture f;
    auto& s = f.scheduler;
    const auto caller = f.process();
    for (bool whole : {false, true})
    {
        const auto pid = f.process();
        const auto tid = f.add_thread(pid);
        std::atomic<bool> ready{}, retired{};
        std::thread reader(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                do
                {
                    const TaskTableLock::Guard table{s.task_table_lock()};
                    const auto group = s.process_group(caller, tid);
                    const auto session = s.session_id(caller, tid);
                    CHECK(!group || group.value() == pid);
                    CHECK(!session || session.value() == pid);
                    CHECK(!s.session_id(caller, 1000000));
                    ready.store(true, std::memory_order_relaxed);
                } while (!retired.load(std::memory_order_relaxed));
            }
        );
        while (!ready.load(std::memory_order_relaxed))
        {
            std::this_thread::yield();
        }
        if (whole)
        {
            CHECK(s.exit_process(pid, 0));
        }
        else
        {
            CHECK(s.exit_thread(pid, tid));
        }
        retired.store(true, std::memory_order_relaxed);
        reader.join();
        CHECK(!s.process_group(caller, tid) && !s.session_id(caller, tid));
        CHECK(s.process_group(caller, pid) && s.session_id(caller, pid));
    }
    expect_clean_checks();
}

Scheduler* frozen_scheduler{};

bool model_frozen(u64 pid) noexcept
{
    return frozen_scheduler && frozen_scheduler->frozen(pid);
}

// Exec with siblings in user mode while the claimer holds the kernel lock
// (spec 4.8; Appendix A 1-C1). CPU 0 runs the step under the kernel lock and
// claims exec for whichever thread of the group it picked; CPUs 1-3 run the
// step for the other threads: pick under the kernel lock, user mode without
// it, then the post-user relock and its frozen check, which skips dispatch
// and goes to put_prev. The claimer's wait releases the kernel lock; without
// that the siblings could never reach put_prev. Each round ends with the
// exec-failure thaw: every sibling is queued again, none was lost. Rounds
// continue past the usual budget until every path occurred
// (race_coverage.hpp).
void exec_quiesces_user_siblings()
{
    Fixture f;
    const auto pid = f.process();
    const ThreadId tids[] = {pid, f.add_thread(pid), f.add_thread(pid), f.add_thread(pid)};
    frozen_scheduler = &f.scheduler;
    smp::bkl_frozen_check = model_frozen;
    test::CoverageRounds rounds{4000, 40000};
    std::atomic<bool> stop{false};
    std::atomic<usize> frozen_skips{0}, dispatches{0}, released{0}, waited{0};
    std::vector<std::thread> siblings;
    for (smp::CpuId cpu = 1; cpu < cpus; ++cpu)
    {
        siblings.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu hosted{cpu};
                usize spin = cpu * 97;
                while (!stop.load(std::memory_order_acquire))
                {
                    smp::bkl_lock();
                    const auto picked = f.scheduler.pick(cpu);
                    // Pick refuses a frozen group under the same lock the claim took.
                    if (picked)
                    {
                        CHECK(!f.scheduler.frozen(pid));
                    }
                    smp::bkl_unlock();
                    if (!picked)
                    {
                        std::this_thread::yield();
                        continue;
                    }
                    // User mode: bounded (a timer tick or the claimer's kick ends it).
                    spin = (spin * 1103515245u + 12345u) % 4096;
                    for (usize i = 0; i < spin; ++i)
                    {
                        std::atomic_signal_fence(std::memory_order_seq_cst);
                    }
                    smp::bkl_lock(); // The post-user relock (enter_unlocked).
                    if (smp::bkl_thread_frozen(pid))
                    {
                        frozen_skips.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        dispatches.fetch_add(1, std::memory_order_relaxed);
                    }
                    f.scheduler.put_prev(cpu);
                    smp::bkl_unlock();
                }
            }
        );
    }
    {
        const smp::ScopedHostedCpu hosted{0};
        ModelHost host{&released};
        usize round = 0;
        const auto covered = [&]
        { return waited.load() > 0 && released.load() > 0 && frozen_skips.load() > 0 && dispatches.load() > 0; };
        while (round < rounds.rounds() || rounds.next(covered()))
        {
            smp::bkl_lock();
            const auto picked = f.scheduler.pick(0);
            if (!picked)
            {
                smp::bkl_unlock();
                std::this_thread::yield();
                continue;
            }
            ++round;
            const auto claimer = picked->ref.tid;
            if (!f.scheduler.group_quiesced(pid, claimer))
            {
                waited.fetch_add(1, std::memory_order_relaxed);
            }
            CHECK(quiesce_group(f.scheduler, pid, claimer, GroupTransition::exec, host) == QuiesceResult::quiesced);
            // Holding the kernel lock again: no sibling runs or is queued.
            CHECK(smp::kernel_lock.owned_by_current_cpu() && f.scheduler.frozen(pid));
            CHECK(f.scheduler.group_quiesced(pid, claimer));
            for (const auto tid : tids)
            {
                if (tid != claimer)
                {
                    CHECK(f.thread(pid, tid).on_cpu == no_cpu && f.entries(pid, tid) == 0);
                    CHECK(f.thread(pid, tid).queued_cpu == no_cpu);
                }
            }
            // A second exec of the group, or an exit, finds the claim.
            CHECK(
                f.scheduler.claim_transition(pid, tids[claimer == tids[1] ? 2 : 1], GroupTransition::exec).outcome
                == Outcome::exec_held
            );
            // The exec fails: the group thaws and every sibling is queued again.
            f.scheduler.unfreeze(pid, claimer);
            CHECK(!f.scheduler.frozen(pid) && f.scheduler.transition(pid) == GroupTransition::none);
            for (const auto tid : tids)
            {
                if (tid != claimer)
                {
                    CHECK(f.entries(pid, tid) == 1 && f.thread(pid, tid).on_cpu == no_cpu);
                }
            }
            f.scheduler.put_prev(0);
            smp::bkl_unlock();
            // The siblings' picks and user stretches overlap the next claim.
            for (usize i = 0; i < (round % 7) * 600; ++i)
            {
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            // A nudged extension round leaves the siblings time to pick and
            // enter their user stretches before the next claim.
            if (rounds.nudged())
            {
                test::nudge();
            }
            else
            {
                std::this_thread::yield();
            }
        }
    }
    stop.store(true, std::memory_order_release);
    for (auto& sibling : siblings)
    {
        sibling.join();
    }
    std::printf(
        "exec_quiesce rounds=%zu min_rounds=%zu waited=%zu released=%zu frozen_skips=%zu dispatches=%zu\n",
        rounds.rounds(),
        rounds.minimum(),
        waited.load(),
        released.load(),
        frozen_skips.load(),
        dispatches.load()
    );
    std::fflush(stdout);
    for (const auto tid : tids)
    {
        CHECK(f.thread(pid, tid).on_cpu == no_cpu && f.entries(pid, tid) == 1);
        CHECK(f.thread(pid, tid).state == ProcessState::runnable);
    }
    CHECK(f.scheduler.audit_queues() == 0);
    smp::bkl_frozen_check = nullptr;
    frozen_scheduler = nullptr;
    expect_clean_checks();
    // The kernel lock was released for siblings in user mode, and some of
    // them came back to find their group frozen.
    CHECK(waited.load() > 0 && released.load() > 0 && frozen_skips.load() > 0 && dispatches.load() > 0);
}

// The step's own kernel-lock hold (src/user/runtime/step_lock.hpp) with the
// model's plain acquire.
struct ModelAcquire
{
    static void take()
    {
        smp::bkl_lock();
    }
};

using ModelStepLock = user::native::BasicStepLock<ModelAcquire>;

// The frozen check at the dispatch acquire (smp-scaling WP6, spec 4.8). The
// siblings run the WP6 step: pick, user mode, the post-capture frozen check
// (a lock-free load) and their free syscalls without the kernel lock; only a
// locked syscall takes it, through the step's own lock hold, whose
// acquisition asks the frozen check: a frozen group's call is kept and the
// thread leaves through put_prev. CPU 0 claims exec holding the lock, as an
// exec syscall does, and quiesces with it released. A locked dispatch never
// runs while its group is frozen, and no sibling is on a CPU while the claim
// holds; some locked calls are refused at the acquire. Rounds continue past
// the usual budget until every path occurred (race_coverage.hpp).
void exec_quiesces_free_siblings()
{
    Fixture f;
    const auto pid = f.process();
    const ThreadId tids[] = {pid, f.add_thread(pid), f.add_thread(pid), f.add_thread(pid)};
    frozen_scheduler = &f.scheduler;
    smp::bkl_frozen_check = model_frozen;
    test::CoverageRounds rounds{3000, 30000};
    std::atomic<bool> stop{false}, claimed{false};
    std::atomic<usize> user_skips{0}, acquire_skips{0}, locked{0}, free_calls{0}, released{0};
    std::vector<std::thread> siblings;
    for (smp::CpuId cpu = 1; cpu < cpus; ++cpu)
    {
        siblings.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu hosted{cpu};
                usize spin = cpu * 97, turn = 0;
                while (!stop.load(std::memory_order_acquire))
                {
                    // Selection takes no kernel lock (spec 4.2).
                    const auto picked = f.scheduler.pick(cpu);
                    if (!picked)
                    {
                        std::this_thread::yield();
                        continue;
                    }
                    CHECK(!claimed.load(std::memory_order_acquire));
                    spin = (spin * 1103515245u + 12345u) % 4096;
                    for (usize i = 0; i < spin; ++i)
                    {
                        std::atomic_signal_fence(std::memory_order_seq_cst);
                    }
                    // The post-capture frozen check, without the lock.
                    if (smp::bkl_thread_frozen(pid))
                    {
                        user_skips.fetch_add(1, std::memory_order_relaxed);
                        f.scheduler.put_prev(cpu);
                        continue;
                    }
                    if (++turn % 2 == 0)
                    {
                        // A free syscall: the claimer waits for its put_prev.
                        free_calls.fetch_add(1, std::memory_order_relaxed);
                        CHECK(!claimed.load(std::memory_order_acquire));
                        f.scheduler.put_prev(cpu);
                        continue;
                    }
                    {
                        ModelStepLock lock;
                        if (lock.take_for(pid))
                        {
                            acquire_skips.fetch_add(1, std::memory_order_relaxed);
                        }
                        else
                        {
                            // Holding the lock no claim can start: the group stays unfrozen.
                            CHECK(!f.scheduler.frozen(pid) && !claimed.load(std::memory_order_acquire));
                            locked.fetch_add(1, std::memory_order_relaxed);
                            for (usize i = 0; i < 64; ++i)
                            {
                                std::atomic_signal_fence(std::memory_order_seq_cst);
                            }
                            CHECK(!f.scheduler.frozen(pid));
                        }
                    }
                    f.scheduler.put_prev(cpu);
                }
            }
        );
    }
    {
        const smp::ScopedHostedCpu hosted{0};
        ModelHost host{&released};
        usize round = 0;
        const auto covered = [&]
        { return released.load() > 0 && acquire_skips.load() > 0 && locked.load() > 0 && free_calls.load() > 0; };
        while (round < rounds.rounds() || rounds.next(covered()))
        {
            const auto picked = f.scheduler.pick(0);
            if (!picked)
            {
                std::this_thread::yield();
                continue;
            }
            ++round;
            const auto claimer = picked->ref.tid;
            {
                // The exec syscall's dispatch: the lock, its frozen check (no
                // other claimer exists), then the claim with the lock held.
                ModelStepLock lock;
                CHECK(!lock.take_for(pid));
                CHECK(quiesce_group(f.scheduler, pid, claimer, GroupTransition::exec, host) == QuiesceResult::quiesced);
                CHECK(smp::kernel_lock.owned_by_current_cpu() && f.scheduler.frozen(pid));
                claimed.store(true, std::memory_order_release);
                for (const auto tid : tids)
                {
                    if (tid != claimer)
                    {
                        CHECK(f.thread(pid, tid).on_cpu == no_cpu && f.thread(pid, tid).queued_cpu == no_cpu);
                    }
                }
                claimed.store(false, std::memory_order_release);
                f.scheduler.unfreeze(pid, claimer);
            }
            f.scheduler.put_prev(0);
            for (usize i = 0; i < (round % 5) * 500; ++i)
            {
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            // A nudged extension round leaves the siblings time to pick and
            // reach their locked calls before the next claim.
            if (rounds.nudged())
            {
                test::nudge();
            }
            else
            {
                std::this_thread::yield();
            }
        }
    }
    stop.store(true, std::memory_order_release);
    for (auto& sibling : siblings)
    {
        sibling.join();
    }
    std::printf(
        "dispatch_acquire rounds=%zu min_rounds=%zu released=%zu acquire_skips=%zu user_skips=%zu locked=%zu "
        "free=%zu\n",
        rounds.rounds(),
        rounds.minimum(),
        released.load(),
        acquire_skips.load(),
        user_skips.load(),
        locked.load(),
        free_calls.load()
    );
    std::fflush(stdout);
    for (const auto tid : tids)
    {
        CHECK(
            f.thread(pid, tid).on_cpu == no_cpu && f.entries(pid, tid) == 1
            && f.thread(pid, tid).state == ProcessState::runnable
        );
    }
    CHECK(f.scheduler.audit_queues() == 0);
    smp::bkl_frozen_check = nullptr;
    frozen_scheduler = nullptr;
    expect_clean_checks();
    CHECK(released.load() > 0 && acquire_skips.load() > 0 && locked.load() > 0 && free_calls.load() > 0);
}

// The housekeeping turn (spec 4.10, step_lock.hpp): CPU 0 waits for the
// kernel lock, the others only try it, and the try-only token comes second.
// A sweep may release the kernel lock in the middle of its turn (a fatal
// signal's finish quiesces the group with it released, rule W0); the token
// alone then keeps a second CPU that takes the lock meanwhile out of the
// sweeps. Locked dispatches on every CPU contend for the lock meanwhile. The
// contended passes continue past the usual budget until a secondary won a
// turn and a turn released the lock (race_coverage.hpp).
void housekeeping_token_exclusion()
{
    // A secondary skips while CPU 0 holds its turn, and leaves the lock and
    // the token as it found them (the try at the lock refuses).
    {
        const smp::ScopedHostedCpu hosted{0};
        ModelStepLock lock;
        const user::native::HousekeepingTurn turn{lock, true};
        CHECK(turn && smp::housekeeping.owned_by_current_cpu());
        std::thread secondary{[]
                              {
                                  const smp::ScopedHostedCpu other{1};
                                  ModelStepLock lock;
                                  const user::native::HousekeepingTurn skipped{lock, false};
                                  CHECK(!skipped && !lock.held() && !smp::kernel_lock.owned_by_current_cpu());
                                  CHECK(!smp::housekeeping.owned_by_current_cpu());
                              }};
        secondary.join();
        CHECK(smp::kernel_lock.owned_by_current_cpu() && smp::housekeeping.owned_by_current_cpu());
    }
    CHECK(!smp::housekeeping.held() && !smp::kernel_lock.owned_by_current_cpu());
    // The token refuses: a secondary's sweep released the kernel lock in the
    // middle of its turn. CPU 0 (waiting) and another secondary (trying) both
    // get the lock, and the token alone refuses their turns.
    {
        std::atomic<int> phase{0};
        std::thread sweeper{
            [&]
            {
                const smp::ScopedHostedCpu hosted{1};
                ModelStepLock lock;
                const user::native::HousekeepingTurn turn{lock, false};
                CHECK(turn && smp::kernel_lock.owned_by_current_cpu() && smp::housekeeping.owned_by_current_cpu());
                smp::bkl_unlock(); // The quiescer's W0 release, inside the turn.
                phase.store(1, std::memory_order_release);
                while (phase.load(std::memory_order_acquire) != 2)
                {
                    std::this_thread::yield();
                }
                smp::bkl_lock();
                CHECK(smp::housekeeping.owned_by_current_cpu());
            }
        };
        while (phase.load(std::memory_order_acquire) != 1)
        {
            std::this_thread::yield();
        }
        {
            const smp::ScopedHostedCpu hosted{0};
            ModelStepLock lock;
            const user::native::HousekeepingTurn refused{lock, true};
            CHECK(!refused && lock.held() && smp::kernel_lock.owned_by_current_cpu());
            CHECK(smp::housekeeping.held() && !smp::housekeeping.owned_by_current_cpu());
        }
        std::thread other{[]
                          {
                              const smp::ScopedHostedCpu hosted{2};
                              ModelStepLock lock;
                              const user::native::HousekeepingTurn refused{lock, false};
                              CHECK(!refused && lock.held() && smp::kernel_lock.owned_by_current_cpu());
                              CHECK(smp::housekeeping.held() && !smp::housekeeping.owned_by_current_cpu());
                          }};
        other.join();
        phase.store(2, std::memory_order_release);
        sweeper.join();
    }
    CHECK(!smp::housekeeping.held() && !smp::kernel_lock.owned_by_current_cpu());
    constexpr usize min_passes = 20000, max_passes = 200000;
    std::atomic<usize> inside{0}, released_turns{0}, token_refusals{0}, secondary_turns{0};
    std::array<usize, cpus> passes{};
    // Set while a turn's holder has the kernel lock released.
    std::atomic<bool> window{false};
    // Set once CPU 0's passes ended.
    std::atomic<bool> cpu0_done{false};
    std::array<std::atomic<usize>, cpus> turns{}, skips{};
    std::vector<std::thread> threads;
    for (smp::CpuId cpu = 0; cpu < cpus; ++cpu)
    {
        threads.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu hosted{cpu};
                usize spin = cpu * 31;
                // Each CPU's own budget; the extension ends once every outcome the
                // final check needs occurred: a turn of CPU 0, a turn of a
                // secondary and a released turn. A host with fewer CPUs than these
                // threads can replay one ordering for a whole budget, either way:
                // - the secondaries run mostly while CPU 0 yields, inside its
                //   released windows, where the token refuses them;
                // - CPU 0, which waits for the lock, gets it just as a secondary's
                //   turn releases it for its window, where the token refuses CPU 0.
                // So past its minimum each side holds off while the other's
                // outcome is missing: the secondaries sleep while CPU 0 has no
                // turn (until it has one or ends), and CPU 0 sleeps while no
                // secondary has one (until one has, or a bound passes). CPU 0's
                // turn goes first when both are missing, so neither waits on the
                // other. A held-off CPU makes no pass. The minimum budget is the
                // race itself, unchanged. CPU 0's refused passes are short, so it
                // can spend its whole budget before the secondaries reach their
                // minimum and hold off: past its budget CPU 0 goes on while it has
                // no turn, for at most a minute (a CPU 0 that never gets a turn
                // still fails the check). A secondary whose budget is spent stays,
                // yielding each pass, while an outcome is missing and CPU 0 still
                // runs.
                test::CoverageRounds budget{min_passes, max_passes};
                const auto covered = [&]
                { return released_turns.load() > 0 && secondary_turns.load() > 0 && turns[0].load() > 0; };
                std::optional<std::chrono::steady_clock::time_point> overtime;
                for (;;)
                {
                    if (budget.rounds() >= budget.minimum())
                    {
                        if (cpu != 0)
                        {
                            while (turns[0].load() == 0 && !cpu0_done.load(std::memory_order_acquire))
                            {
                                test::nudge();
                            }
                        }
                        else
                        {
                            for (usize waited = 0;
                                 turns[0].load() > 0 && secondary_turns.load() == 0 && waited < 100000;
                                 ++waited)
                            {
                                test::nudge();
                            }
                        }
                    }
                    const bool budgeted = budget.next(covered());
                    if (!budgeted && cpu == 0)
                    {
                        const auto now = std::chrono::steady_clock::now();
                        if (!overtime)
                        {
                            overtime = now + std::chrono::minutes(1);
                        }
                        if (turns[0].load() > 0 || now > *overtime)
                        {
                            break;
                        }
                    }
                    if (!budgeted && cpu != 0 && (covered() || cpu0_done.load(std::memory_order_acquire)))
                    {
                        break;
                    }
                    ++passes[cpu];
                    if (!budgeted)
                    {
                        std::this_thread::yield();
                    }
                    spin = (spin * 1103515245u + 12345u) % 256;
                    {
                        ModelStepLock lock;
                        const user::native::HousekeepingTurn turn{lock, cpu == 0};
                        if (turn)
                        {
                            CHECK(smp::kernel_lock.owned_by_current_cpu() && smp::housekeeping.owned_by_current_cpu());
                            CHECK(inside.fetch_add(1, std::memory_order_acq_rel) == 0);
                            for (usize i = 0; i < 32; ++i)
                            {
                                std::atomic_signal_fence(std::memory_order_seq_cst);
                            }
                            if (spin % 5 == 0)
                            {
                                // A sweep that quiesces: the lock goes, the turn stays.
                                window.store(true, std::memory_order_seq_cst);
                                smp::bkl_unlock();
                                for (usize i = 0; i < 64 + spin; ++i)
                                {
                                    std::atomic_signal_fence(std::memory_order_seq_cst);
                                }
                                std::this_thread::yield();
                                smp::bkl_lock();
                                window.store(false, std::memory_order_seq_cst);
                                released_turns.fetch_add(1, std::memory_order_relaxed);
                                CHECK(smp::housekeeping.owned_by_current_cpu());
                            }
                            CHECK(inside.fetch_sub(1, std::memory_order_acq_rel) == 1);
                            turns[cpu].fetch_add(1, std::memory_order_relaxed);
                            if (cpu != 0)
                            {
                                secondary_turns.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                        else
                        {
                            // A skipped turn holds no token. Holding the lock, it
                            // was refused by the token alone: another CPU's turn
                            // is in its released window (it cannot take the lock
                            // back while this CPU holds it).
                            CHECK(!smp::housekeeping.owned_by_current_cpu());
                            if (lock.held())
                            {
                                CHECK(window.load(std::memory_order_seq_cst) && smp::housekeeping.held());
                                token_refusals.fetch_add(1, std::memory_order_relaxed);
                            }
                            else
                            {
                                CHECK(cpu != 0); // CPU 0 waits for the lock.
                            }
                            skips[cpu].fetch_add(1, std::memory_order_relaxed);
                        }
                    }
                    CHECK(!smp::kernel_lock.owned_by_current_cpu());
                    // A locked dispatch between turns.
                    if (spin % 3 == 0)
                    {
                        ModelStepLock lock;
                        lock.take();
                        for (usize i = 0; i < spin; ++i)
                        {
                            std::atomic_signal_fence(std::memory_order_seq_cst);
                        }
                    }
                }
                if (cpu == 0)
                {
                    cpu0_done.store(true, std::memory_order_release);
                }
            }
        );
    }
    for (auto& thread : threads)
    {
        thread.join();
    }
    CHECK(!smp::housekeeping.held() && !smp::kernel_lock.owned_by_current_cpu());
    usize all_turns = 0, all_skips = 0, all_passes = 0;
    for (smp::CpuId cpu = 0; cpu < cpus; ++cpu)
    {
        CHECK(passes[cpu] >= min_passes && turns[cpu].load() + skips[cpu].load() == passes[cpu]);
        all_turns += turns[cpu].load();
        all_skips += skips[cpu].load();
        all_passes += passes[cpu];
    }
    std::printf(
        "housekeeping_turn passes=%zu min_passes=%zu cpu0=%zu/%zu turns=%zu skips=%zu released=%zu "
        "token_refusals=%zu\n",
        all_passes,
        cpus * min_passes,
        turns[0].load(),
        skips[0].load(),
        all_turns,
        all_skips,
        released_turns.load(),
        token_refusals.load()
    );
    std::fflush(stdout);
    // CPU 0 is refused only by a turn that released the lock; how often the
    // passes collide depends on how the host interleaves the threads.
    CHECK(turns[0].load() > 0 && all_turns > turns[0].load() && released_turns.load() > 0);
    expect_clean_checks();
}

// A sibling held in user mode by CPU 1 until the test lets it return.
struct HeldSibling
{
    Fixture& f;
    ProcessId pid;
    ThreadId tid;
    std::atomic<bool> release{false};
    std::atomic<bool> frozen_seen{false};
    std::thread cpu;

    HeldSibling(Fixture& fixture, ProcessId process, ThreadId thread)
        : f(fixture)
        , pid(process)
        , tid(thread)
        , cpu(
              [this]
              {
                  const smp::ScopedHostedCpu hosted{1};
                  while (!release.load(std::memory_order_acquire))
                  {
                      std::this_thread::yield();
                  }
                  smp::bkl_lock();
                  frozen_seen.store(smp::bkl_thread_frozen(pid), std::memory_order_relaxed);
                  f.scheduler.put_prev(1);
                  smp::bkl_unlock();
              }
          )
    {
    }

    ~HeldSibling()
    {
        release.store(true, std::memory_order_release);
        if (cpu.joinable())
        {
            cpu.join();
        }
    }
};

// Exit beats exec (spec 4.8): a kill lands while the exec claimer waits with
// the kernel lock released. The exec's commit check finds the pending exit
// and its claim becomes an exit claim; the claimer's finish sees it held.
// A second exec of the group is refused while the first runs (double exec).
void exit_beats_exec()
{
    Fixture f;
    const auto pid = f.process();
    const auto sibling = f.add_thread(pid);
    frozen_scheduler = &f.scheduler;
    smp::bkl_frozen_check = model_frozen;
    f.run(1, pid, sibling); // In user mode on CPU 1.
    f.run(0, pid, pid);
    std::atomic<usize> released{0};
    {
        HeldSibling held{f, pid, sibling};
        std::thread killer(
            [&]
            {
                const smp::ScopedHostedCpu hosted{2};
                // A cross-process kill: under the kernel lock the claimer released.
                while (released.load(std::memory_order_acquire) == 0)
                {
                    std::this_thread::yield();
                }
                smp::bkl_lock();
                CHECK(f.scheduler.claim_transition(pid, sibling, GroupTransition::exec).outcome == Outcome::exec_held);
                CHECK(f.scheduler.request_group_exit(pid, {0, 9}) == 0); // The exec claim runs: no probe, no kick.
                smp::bkl_unlock();
                held.release.store(true, std::memory_order_release);
            }
        );
        const smp::ScopedHostedCpu hosted{0};
        ModelHost host{&released};
        smp::bkl_lock();
        CHECK(quiesce_group(f.scheduler, pid, pid, GroupTransition::exec, host) == QuiesceResult::quiesced);
        killer.join();
        held.cpu.join();
        CHECK(held.frozen_seen.load());
        const auto superseded = f.scheduler.exec_superseded(pid, pid);
        CHECK(superseded && superseded->signal == 9);
        CHECK(f.scheduler.transition(pid) == GroupTransition::exit && f.scheduler.frozen(pid));
        CHECK(f.scheduler.claim_transition(pid, pid, GroupTransition::exit).outcome == Outcome::held);
        CHECK(f.scheduler.claim_transition(pid, sibling, GroupTransition::exit).outcome == Outcome::exit_held);
        // The frozen sibling is not queued; the group is finished in place.
        CHECK(f.entries(pid, sibling) == 0 && f.thread(pid, sibling).on_cpu == no_cpu);
        CHECK(f.scheduler.exit_process(pid, 0));
        f.scheduler.put_prev(0);
        smp::bkl_unlock();
    }
    // An exit wanted while an exec runs sets pending_exit; the exec claimer
    // aborts at its commit check.
    const auto other = f.process();
    const auto peer = f.add_thread(other);
    CHECK(f.scheduler.claim_transition(other, other, GroupTransition::exec).outcome == Outcome::claimed);
    CHECK(f.scheduler.claim_transition(other, peer, GroupTransition::exit, {3, 0}).outcome == Outcome::exit_pending);
    CHECK(f.scheduler.exit_pending(other));
    const auto request = f.scheduler.exec_superseded(other, other);
    CHECK(request && request->code == 3 && request->signal == 0);
    smp::bkl_frozen_check = nullptr;
    frozen_scheduler = nullptr;
    expect_clean_checks();
    std::printf("exit_beats_exec released=%zu\n", released.load());
}

// Kill of an all-parked process (spec 4.8): every thread waits off its CPU.
// The kill sets pending_exit, probes each thread and queues it while
// completions of some of those waits race it on other CPUs. Each thread ends
// queued exactly once, and pick admits it in whatever state it is: blocked
// ones probed, so the delivery point runs before any wait resumes.
void kill_all_parked()
{
    constexpr usize rounds = 2000;
    usize blocked_admitted = 0;
    for (usize round = 0; round < rounds; ++round)
    {
        Fixture f;
        const auto pid = f.process();
        const ThreadId tids[] = {pid, f.add_thread(pid), f.add_thread(pid)};
        std::array<WaitTicket, 3> tickets{};
        for (usize i = 0; i < 3; ++i)
        {
            f.run(static_cast<smp::CpuId>(i), pid, tids[i]);
            tickets[i] = f.park(static_cast<smp::CpuId>(i), ThreadWaitReason::futex, 0x1000 + i);
        }
        std::atomic<bool> go{false};
        std::thread waker(
            [&]
            {
                const smp::ScopedHostedCpu hosted{1};
                while (!go.load(std::memory_order_acquire))
                {
                }
                static_cast<void>(f.scheduler.complete_wait(tickets[round % 3], WaitCompletion::ready));
            }
        );
        std::thread killer(
            [&]
            {
                const smp::ScopedHostedCpu hosted{2};
                while (!go.load(std::memory_order_acquire))
                {
                }
                CHECK(f.scheduler.request_group_exit(pid, {0, 9}) == 0); // Nothing ran: no kick.
            }
        );
        go.store(true, std::memory_order_release);
        waker.join();
        killer.join();
        CHECK(f.scheduler.exit_pending(pid));
        for (usize i = 0; i < 3; ++i)
        {
            const auto& thread = f.thread(pid, tids[i]);
            CHECK(f.entries(pid, tids[i]) == 1 && thread.on_cpu == no_cpu);
            CHECK(thread.state == ProcessState::runnable || (thread.state == ProcessState::blocked && thread.probe));
        }
        // Pick admits every thread, blocked or not.
        const smp::ScopedHostedCpu hosted{3};
        for (usize i = 0; i < 3; ++i)
        {
            const auto picked = f.scheduler.pick(3);
            CHECK(picked && picked->ref.pid == pid);
            blocked_admitted += picked->probed;
            f.scheduler.put_prev(3);
            CHECK(f.scheduler.exit_pending(pid));
        }
        const auto request = f.scheduler.pending_exit(pid);
        CHECK(request && request->signal == 9);
    }
    expect_clean_checks();
    CHECK(blocked_admitted > 0);
    std::printf("kill_all_parked rounds=%zu blocked_admitted=%zu\n", rounds, blocked_admitted);
}

// SIGCONT with a pending probe (spec 4.9): a probe set while the process is
// stopped keeps no queue entry; the continue queues the thread and pick
// admits it blocked. Raced: probes on one CPU, stop and continue on another.
void sigcont_with_probe()
{
    {
        Fixture f;
        const auto pid = f.process();
        f.run(0, pid, pid);
        const auto ticket = f.park(0, ThreadWaitReason::pipe_read, 7);
        CHECK(f.scheduler.stop_process(pid, 19));
        CHECK(f.scheduler.probe_wait(ticket));
        CHECK(f.thread(pid).probe && f.entries(pid, pid) == 0);
        CHECK(!f.scheduler.pick(1));
        CHECK(f.scheduler.audit_queues() == 0); // A stopped group is not an orphan.
        CHECK(f.scheduler.continue_process(pid));
        CHECK(f.entries(pid, pid) == 1);
        const smp::ScopedHostedCpu hosted{1};
        const auto picked = f.scheduler.pick(1);
        CHECK(picked && picked->probed && f.thread(pid).state == ProcessState::blocked);
        f.scheduler.put_prev(1);
    }
    constexpr usize rounds = 4000;
    usize stopped_first = 0;
    Fixture f;
    const auto pid = f.process();
    f.run(0, pid, pid);
    auto ticket = f.park(0, ThreadWaitReason::pipe_read, 9);
    for (usize round = 0; round < rounds; ++round)
    {
        std::atomic<bool> go{false};
        std::atomic<bool> probed{false}, unqueued{false};
        std::thread prober(
            [&]
            {
                const smp::ScopedHostedCpu hosted{1};
                while (!go.load(std::memory_order_acquire))
                {
                }
                probed.store(f.scheduler.probe_wait(ticket), std::memory_order_relaxed);
                // Probed while stopped: no entry until the continue.
                const auto pinned = f.scheduler.pin(pid);
                unqueued.store(
                    pinned && pinned.slot()->queued_cpu[0].load(std::memory_order_acquire) == no_cpu,
                    std::memory_order_relaxed
                );
            }
        );
        std::thread job(
            [&]
            {
                const smp::ScopedHostedCpu hosted{2};
                while (!go.load(std::memory_order_acquire))
                {
                }
                CHECK(f.scheduler.stop_process(pid, 19));
                if (round % 2)
                {
                    std::this_thread::yield();
                }
                CHECK(f.scheduler.continue_process(pid));
            }
        );
        go.store(true, std::memory_order_release);
        prober.join();
        job.join();
        CHECK(probed.load());
        // Continued: the probed thread is queued exactly once, whichever ran first.
        CHECK(f.entries(pid, pid) == 1 && f.thread(pid).probe);
        stopped_first += unqueued.load();
        const smp::ScopedHostedCpu hosted{3};
        const auto picked = f.scheduler.pick(3);
        CHECK(picked && picked->probed);
        f.scheduler.begin_probe(3);
        // The resume finds no signal: the wait parks again, unprobed.
        f.scheduler.put_prev(3);
        CHECK(f.entries(pid, pid) == 0 && f.thread(pid).wait_registration.pending(ticket));
    }
    expect_clean_checks();

    std::printf("sigcont_with_probe rounds=%zu probed_while_stopped=%zu\n", rounds, stopped_first);
}

// fork against kill(-pgrp) (spec 4.12): the killer enumerates the group and
// sets pending_exit on each member under the task table; the forker creates
// a child and publishes it under the task table after checking its parent.
// Whatever the order, no published child of a killed parent escapes: each
// one either was enumerated (it has pending_exit) or its publish saw the
// parent's pending exit and was undone. Rounds continue past the usual
// budget until both outcomes occurred (race_coverage.hpp).
void timer_owners()
{
    std::barrier phase{2};
    std::array<time::IntervalTimer, 2> timers{};
    std::array<std::thread, 2> workers;
    for (usize slot = 0; slot < 2; ++slot)
    {
        workers[slot] = std::thread(
            [&, slot]
            {
                const smp::ScopedHostedCpu cpu{static_cast<smp::CpuId>(slot + 1)};
                for (usize round = 0; round < 64; ++round)
                {
                    {
                        const user::native::TimerOwner owner(slot);
                        timers[slot].set(round, {5, 0}, false);
                        phase.arrive_and_wait();
                        CHECK(!smp::signal_gate.owned_by_current_cpu() && !smp::kernel_lock.owned_by_current_cpu());
                        CHECK(timers[slot].get(round).value == 5);
                    }
                    phase.arrive_and_wait();
                    {
                        const user::native::TimerOwner migrated(slot ^ 1);
                        CHECK(timers[slot ^ 1].expire(round + 5));
                        CHECK(!timers[slot ^ 1].expire(round + 5));
                    }
                    phase.arrive_and_wait();
                }
            }
        );
    }
    for (auto& thread : workers)
    {
        thread.join();
    }
    CHECK(smp::signal_gate.try_enter());
    smp::signal_gate.leave();
    expect_clean_checks();
}

void private_copy_versus_close()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    const auto owner = f.process();
    s.find(owner)->set_credentials(user::root_credentials());
    const auto fd = s.create_job(owner, true);
    CHECK(fd);
    auto& files = s.find(owner)->resources();
    auto control = s.pin_descriptor(files, fd.value(), true);
    const auto parent = s.fork_process(owner, false).value();
    CHECK(s.publish_fork(owner, parent, &control));
    s.find(parent)->leader().native_active = true;
    CHECK(s.set_runnable(parent));
    CHECK(s.activate(parent, 0));
    CHECK(s.find(parent)->resources().memory.add_area({0x100000, 4096, 3}));
    static std::barrier rendezvous{2};
    smp::hosted_process_work = [](smp::ProcessPhase phase)
    {
        CHECK(phase == smp::ProcessPhase::copy);
        CHECK(!smp::kernel_lock.owned_by_current_cpu() && !smp::signal_gate.owned_by_current_cpu());
        rendezvous.arrive_and_wait();
        rendezvous.arrive_and_wait();
    };
    std::thread closer(
        [&]
        {
            const smp::ScopedHostedCpu peer{1};
            rendezvous.arrive_and_wait();
            {
                const smp::BklGuard lock;
                CHECK(smp::signal_gate.enter());
                CHECK(s.process_count() == 2 && !s.pin(parent + 1));
                CHECK(s.close_descriptor(files, fd.value()));
                CHECK(s.job_status(*control.get()).sealed);
                smp::signal_gate.leave();
            }
            rendezvous.arrive_and_wait();
        }
    );
    {
        const smp::BklGuard lock;
        CHECK(smp::signal_gate.enter());
        auto child = s.fork_process(parent);
        CHECK(!child && child.status().code() == StatusCode::denied);
        CHECK(smp::kernel_lock.owned_by_current_cpu() && smp::signal_gate.owned_by_current_cpu());
        smp::signal_gate.leave();
    }
    closer.join();
    smp::hosted_process_work = nullptr;
    CHECK(s.process_count() == 2 && s.find(parent)->children().empty());
    s.put_prev(0);
    expect_clean_checks();
}

// Parent and late killer both arrive during the frozen owner's drain.
void exit_reparents_while_draining()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    f.context.mode = arch::PrivilegeMode::user;
    const auto init = s.create_init_process(f.context).value();
    f.thread(init).native_active = true;
    CHECK(s.set_runnable(init));
    const auto parent = f.process();
    const auto child = s.fork_process(parent).value();
    f.thread(child).native_active = true;
    CHECK(s.set_runnable(child));
    CHECK(s.activate(child, 0));
    static std::barrier phase{2};
    smp::hosted_process_work = [](smp::ProcessPhase work)
    {
        CHECK(work == smp::ProcessPhase::destroy);
        CHECK(!smp::kernel_lock.owned_by_current_cpu() && !smp::signal_gate.owned_by_current_cpu());
        phase.arrive_and_wait();
        phase.arrive_and_wait();
    };
    std::thread peer(
        [&]
        {
            const smp::ScopedHostedCpu other{1};
            phase.arrive_and_wait();
            {
                const smp::BklGuard lock;
                CHECK(smp::signal_gate.enter());
                auto view = s.pin(child);
                CHECK(view && view->parent_pid() == parent && s.frozen(child));
                CHECK(!s.request_group_exit(child, {0, 9}));
                CHECK(
                    s.claim_transition(child, SchedulerState::kernel_claimer(1), GroupTransition::exit).outcome
                    == Outcome::exit_held
                );
                CHECK(s.exit_process(parent, 7));
                CHECK(view->parent_pid() == init);
                CHECK(s.wait_process(init, child).status().code() == StatusCode::would_block);
                smp::signal_gate.leave();
            }
            phase.arrive_and_wait();
        }
    );
    {
        const smp::BklGuard lock;
        CHECK(smp::signal_gate.enter());
        CHECK(s.claim_transition(child, child, GroupTransition::exit, {42, 0}).outcome == Outcome::claimed);
        CHECK(s.group_quiesced(child, child));
        s.drain_exiting_files(*s.find(child));
        CHECK(s.find(child)->parent_pid() == init && s.find(parent)->children().empty());
        CHECK(s.exit_process(child, 42));
        CHECK(!s.wait_process(parent, child));
        CHECK(s.wait_process(init, child).value() == 42);
        CHECK(s.find(init)->children().empty());
        smp::signal_gate.leave();
    }
    peer.join();
    smp::hosted_process_work = nullptr;
    expect_clean_checks();
}

void exit_wait_reader()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    const auto parent = f.process();
    const auto child = s.fork_process(parent).value();
    std::barrier phase{2};
    std::thread reader(
        [&]
        {
            const smp::ScopedHostedCpu peer{1};
            auto view = s.pin(child);
            CHECK(view && view->pid() == child);
            phase.arrive_and_wait();
            {
                const smp::BklGuard lock;
                CHECK(s.exit_process(child, 42));
            }
            phase.arrive_and_wait();
            phase.arrive_and_wait();
            CHECK(view->pid() == child && view->exit_code() == 42 && view.slot()->state() == ProcessLifecycle::reaped);
            view.release();
        }
    );
    ProcessSlot* slot{};
    {
        ReapBatch reaps;
        {
            const smp::BklGuard lock;
            phase.arrive_and_wait();
            CHECK(s.wait_process(parent, child).status().code() == StatusCode::would_block);
        }
        phase.arrive_and_wait();
        {
            const smp::BklGuard lock;
            slot = s.pin(child).slot();
            CHECK(s.wait_process(parent, child).value() == 42);
            CHECK(!s.wait_process(parent, child) && !s.pin(child) && s.find(parent)->children().empty());
        }
        phase.arrive_and_wait();
        reader.join();
        CHECK(slot->state() == ProcessLifecycle::reaped && slot->pins == 1);
    }
    CHECK(slot->state() == ProcessLifecycle::free);
    expect_clean_checks();
}

void fork_versus_group_kill()
{
    test::CoverageRounds rounds{2000, 20000};
    usize refused = 0, killed_children = 0;
    for (usize round = 0; rounds.next(refused > 0 && killed_children > 0); ++round)
    {
        // A nudged extension round delays the fork while no publish was
        // refused, else the kill.
        const bool nudged = rounds.nudged();
        const bool fork_late = nudged && refused == 0, kill_late = nudged && refused != 0;
        Fixture f;
        const auto parent = f.process();
        std::atomic<bool> go{false};
        std::atomic<ProcessId> child{0};
        Status published{};
        std::thread forker(
            [&]
            {
                const smp::ScopedHostedCpu hosted{0};
                while (!go.load(std::memory_order_acquire))
                {
                }
                if (fork_late)
                {
                    test::nudge();
                }
                auto made = f.scheduler.fork_process(parent, false);
                CHECK(made);
                auto* staged = f.scheduler.staged_fork(parent, made.value());
                CHECK(staged);
                staged->leader().native_active = true;
                child.store(made.value(), std::memory_order_release);
                published = f.scheduler.publish_fork(parent, made.value());
            }
        );
        std::thread killer(
            [&]
            {
                const smp::ScopedHostedCpu hosted{1};
                while (!go.load(std::memory_order_acquire))
                {
                }
                if (round % 3 == 0)
                {
                    std::this_thread::yield();
                }
                if (kill_late)
                {
                    test::nudge();
                }
                const TaskTableLock::Guard table{f.scheduler.task_table_lock()};
                std::array<ProcessId, max_processes> members{};
                usize count = 0;
                for (const auto& process : f.scheduler.processes())
                {
                    if (process.process_group_id() == f.scheduler.find(parent)->process_group_id())
                    {
                        members[count++] = process.pid();
                    }
                }
                for (usize i = 0; i < count; ++i)
                {
                    static_cast<void>(f.scheduler.request_group_exit(members[i], {0, 9}));
                }
            }
        );
        go.store(true, std::memory_order_release);
        forker.join();
        killer.join();
        CHECK(f.scheduler.exit_pending(parent));
        const auto id = child.load();
        if (!published)
        {
            CHECK(published.code() == StatusCode::interrupted);
            ++refused;
            CHECK(!f.scheduler.find(id) && f.scheduler.find(parent)->children().empty());
            CHECK(f.scheduler.discard_fork(parent, id));
        }
        else
        {
            CHECK(f.scheduler.exit_pending(id));
            ++killed_children;
        }
    }
    std::printf(
        "fork_vs_group_kill rounds=%zu min_rounds=%zu refused=%zu killed_children=%zu\n",
        rounds.rounds(),
        rounds.minimum(),
        refused,
        killed_children
    );
    std::fflush(stdout);
    expect_clean_checks();
    CHECK(refused > 0 && killed_children > 0);
}

// stop/continue against wakes (spec 4.9): CPU 1 runs the thread and parks it
// in a wait, CPU 2 completes its waits, CPU 3 stops and continues the
// process. A stopped process is never picked, and once everything settles
// and the process is continued, nothing was lost: the audit finds no
// runnable thread without an entry and no completed wait still blocked.
void stop_continue_versus_wake()
{
    Fixture f;
    const auto pid = f.process();
    std::atomic<bool> stop{false};
    std::atomic<u64> armed{0};
    std::atomic<usize> picks{0}, wakes{0}, stops{0};
    std::atomic<WaitTicket*> latest{nullptr};
    std::array<WaitTicket, 2> slots{};
    std::thread runner(
        [&]
        {
            const smp::ScopedHostedCpu hosted{1};
            usize index = 0;
            while (!stop.load(std::memory_order_acquire))
            {
                const auto picked = f.scheduler.pick(1);
                if (!picked)
                {
                    continue;
                }
                picks.fetch_add(1, std::memory_order_relaxed);
                if (picked->probed)
                {
                    f.scheduler.put_prev(1);
                    continue;
                }
                auto ticket = f.scheduler.register_current_wait(ThreadWaitReason::pipe_read, 3);
                CHECK(ticket);
                slots[index] = ticket.value();
                latest.store(&slots[index], std::memory_order_release);
                index ^= 1;
                f.scheduler.put_prev(1);
            }
        }
    );
    std::thread waker(
        [&]
        {
            const smp::ScopedHostedCpu hosted{2};
            while (!stop.load(std::memory_order_acquire))
            {
                if (auto* ticket = latest.exchange(nullptr, std::memory_order_acq_rel))
                {
                    wakes.fetch_add(
                        f.scheduler.complete_wait(*ticket, WaitCompletion::ready),
                        std::memory_order_relaxed
                    );
                }
            }
        }
    );
    std::thread job(
        [&]
        {
            const smp::ScopedHostedCpu hosted{3};
            while (!stop.load(std::memory_order_acquire))
            {
                CHECK(f.scheduler.stop_process(pid, 19));
                stops.fetch_add(1, std::memory_order_relaxed);
                for (int spin = 0; spin < 64; ++spin)
                {
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                }
                CHECK(f.scheduler.continue_process(pid));
            }
        }
    );
    // Until every side made progress (race_coverage.hpp).
    const auto ran = test::run_until_covered(
        std::chrono::milliseconds(1500),
        std::chrono::seconds(30),
        [&] { return picks.load() > 100 && wakes.load() > 100 && stops.load() > 100; }
    );
    stop.store(true, std::memory_order_release);
    runner.join();
    waker.join();
    job.join();
    std::printf(
        "stop_continue_vs_wake ms=%zu picks=%zu wakes=%zu stops=%zu\n",
        ran,
        picks.load(),
        wakes.load(),
        stops.load()
    );
    std::fflush(stdout);
    const auto& thread = f.thread(pid);
    CHECK(thread.on_cpu == no_cpu);
    if (thread.state == ProcessState::runnable)
    {
        CHECK(f.entries(pid, pid) == 1);
    }
    else
    {
        CHECK(thread.state == ProcessState::blocked && thread.wait_registration.active());
    }
    CHECK(f.scheduler.audit_queues() == 0);
    expect_clean_checks();
    CHECK(picks.load() > 100 && wakes.load() > 100 && stops.load() > 100);
}
} // namespace

// With no argument every model runs (the runner); naming models runs only
// those, for repeating one under a pinned or loaded host.
int main(int argc, char** argv)
{
#if defined(OK_LOCK_DEBUG)
    if (argc < 2)
    {
        reader_discipline();
    }
#endif
    constexpr std::array<std::pair<std::string_view, void (*)()>, 15> models{{
        {"native_adoption_versus_pick", native_adoption_versus_pick},
        {"exit_versus_remote_dispatch", exit_versus_remote_dispatch},
        {"lineage_versus_retirement", lineage_versus_retirement},
        {"exec_quiesces_user_siblings", exec_quiesces_user_siblings},
        {"exec_quiesces_free_siblings", exec_quiesces_free_siblings},
        {"housekeeping_token_exclusion", housekeeping_token_exclusion},
        {"exit_beats_exec", exit_beats_exec},
        {"kill_all_parked", kill_all_parked},
        {"sigcont_with_probe", sigcont_with_probe},
        {"timer_owners", timer_owners},
        {"private_copy_versus_close", private_copy_versus_close},
        {"exit_reparents_while_draining", exit_reparents_while_draining},
        {"exit_wait_reader", exit_wait_reader},
        {"fork_versus_group_kill", fork_versus_group_kill},
        {"stop_continue_versus_wake", stop_continue_versus_wake},
    }};
    for (const auto& [name, model] : models)
    {
        bool selected = argc < 2;
        for (int i = 1; i < argc; ++i)
        {
            selected = selected || name == argv[i];
        }
        if (selected)
        {
            model();
        }
    }
    for (int i = 1; i < argc; ++i)
    {
        bool known = false;
        for (const auto& [name, model] : models)
        {
            known = known || name == argv[i];
        }
        if (!known)
        {
            std::fprintf(stderr, "unknown model %s\n", argv[i]);
            return 2;
        }
    }
    std::printf(
        "OK_GROUP_TRANSITION scope=model checks=%zu model_cpus=%zu guest=0 hardware_smp=0\n",
        checks.load(),
        cpus
    );
}
