// Deadlines (smp-scaling WP4b, spec 4.6): the indexed min-heap against a
// reference model, its full 9,216-key capacity, and the scheduler's use of it
// on the real spin locks (OK_HOSTED_LOCK_MODEL, OK_LOCK_DEBUG): one deadline
// per wait, removal on completion, the timeout, retry and probe actions,
// process keys, batched expiry and expiry racing completion on host threads.
// Host threads stand in for CPUs; no guest runs (scope=model).
#include "../../src/user/runtime/deadline_service.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/return_work.hpp"
#include "race_coverage.hpp"

#include <algorithm>
#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <random>
#include <thread>
#include <vector>

#if !defined(OK_HOSTED_LOCK_MODEL)
#error "the deadline races need the real spin locks"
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
using Heap = DeadlineHeap<deadline_keys>;
constexpr auto never = Heap::never;

void expect_clean_checks()
{
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        CHECK(smp::lock_violation_count(cpu) == 0);
    }
    CHECK(smp::check_total(smp::KernelCheck::queue) == 0);
    CHECK(smp::check_total(smp::KernelCheck::pin) == 0);
    CHECK(smp::check_total(smp::KernelCheck::audit_repairs) == 0);
}

// Random set, move, remove and pop against a reference array: the earliest,
// every key's deadline, the size and the heap invariants agree after every
// operation, and pops come out in deadline order.
void heap_against_model()
{
    auto heap = std::make_unique<Heap>();
    std::array<std::optional<u64>, deadline_keys> model{};
    std::mt19937_64 random{0x5eed};
    usize pops = 0, moves = 0;
    for (usize operation = 0; operation < 200000; ++operation)
    {
        const auto key = static_cast<u32>(random() % deadline_keys);
        const u64 deadline = random() % 5000;
        switch (random() % 4)
        {
            case 0:
            case 1:
                moves += model[key].has_value();
                CHECK(heap->set(key, deadline));
                model[key] = deadline;
                break;
            case 2:
                CHECK(heap->remove(key) == model[key].has_value());
                model[key].reset();
                break;
            default:
            {
                const u64 now = random() % 5000;
                u64 lowest = never;
                for (const auto& entry : model)
                {
                    if (entry && *entry < lowest)
                    {
                        lowest = *entry;
                    }
                }
                const auto popped = heap->pop_due(now);
                CHECK(popped.has_value() == (lowest <= now));
                if (popped)
                {
                    CHECK(model[*popped] && *model[*popped] == lowest);
                    model[*popped].reset();
                    ++pops;
                }
            }
        }
        if (operation % 97 == 0)
        {
            CHECK(heap->consistent());
            usize present = 0;
            u64 lowest = never;
            for (usize k = 0; k < deadline_keys; ++k)
            {
                CHECK(heap->contains(static_cast<u32>(k)) == model[k].has_value());
                CHECK(heap->when(static_cast<u32>(k)) == (model[k] ? *model[k] : never));
                present += model[k].has_value();
                if (model[k] && *model[k] < lowest)
                {
                    lowest = *model[k];
                }
            }
            CHECK(heap->size() == present && heap->earliest() == lowest);
        }
    }
    // Draining pops every key in deadline order.
    u64 previous = 0;
    while (const auto popped = heap->pop_due(never - 1))
    {
        CHECK(model[*popped] && *model[*popped] >= previous);
        previous = *model[*popped];
        model[*popped].reset();
    }
    CHECK(heap->empty() && heap->earliest() == never && heap->consistent());
    for (const auto& entry : model)
    {
        CHECK(!entry);
    }
    CHECK(pops > 1000 && moves > 1000);
    std::printf("heap_model operations=200000 pops=%zu moves=%zu\n", pops, moves);
}

// Every key at once: 8,192 thread keys and 1,024 process keys fit; a set of a
// present key moves it and never grows the heap; out-of-range keys are refused.
void heap_capacity()
{
    auto wide = std::make_unique<DeadlineHeap<263168>>();
    for (u32 key : {65534u, 65535u, 65536u, 262143u, 263167u})
    {
        CHECK(wide->set(key, key));
        CHECK(wide->when(key) == key);
        WaitRegistration registration;
        auto ticket = registration.arm(1, 2, key);
        CHECK(ticket && ticket.value().index == key);
        auto stale = ticket.value();
        stale.index ^= 65536;
        CHECK(!registration.complete(stale, WaitCompletion::ready));
        CHECK((ThreadHandle{key, 2}.valid()));
    }
    for (u32 key : {65534u, 65535u, 65536u, 262143u, 263167u})
    {
        CHECK(wide->pop_due(key) == key);
    }
    for (u32 key = 0; key < 263168; ++key)
    {
        CHECK(wide->set(key, key));
    }
    CHECK(wide->consistent() && wide->remove(263167) && wide->consistent());

    auto heap = std::make_unique<Heap>();
    for (usize key = 0; key < deadline_keys; ++key)
    {
        CHECK(heap->set(static_cast<u32>(key), deadline_keys - key));
    }
    CHECK(heap->size() == deadline_keys && heap->consistent() && heap->earliest() == 1);
    for (usize key = 0; key < deadline_keys; key += 3)
    {
        CHECK(heap->set(static_cast<u32>(key), 10000 + key));
    }
    CHECK(heap->size() == deadline_keys && heap->consistent());
    CHECK(!heap->set(static_cast<u32>(deadline_keys), 1) && !heap->remove(static_cast<u32>(deadline_keys)));
    usize popped = 0;
    while (const auto key = heap->pop_due(never - 1))
    {
        CHECK(heap->when(*key) == never && heap->consistent());
        ++popped;
    }
    CHECK(popped == deadline_keys && heap->empty());
}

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
        auto pid = scheduler.create_user_process("deadline", context);
        CHECK(pid);
        thread(pid.value()).native_active = true;
        CHECK(scheduler.set_runnable(pid.value()));
        return pid.value();
    }

    ThreadControlBlock& thread(ProcessId pid)
    {
        return *scheduler.find_thread(pid, pid);
    }

    u32 key(ProcessId pid)
    {
        return scheduler.find(pid)->thread_index(thread(pid));
    }

    void run(ProcessId pid, smp::CpuId cpu = 0)
    {
        const auto picked = scheduler.pick(cpu);
        CHECK(picked && picked->ref.pid == pid);
    }

    // Arms a wait of `pid` on CPU 0 and parks it.
    WaitTicket park(ProcessId pid, ThreadWaitReason reason = ThreadWaitReason::deadline)
    {
        run(pid);
        auto wait = scheduler.register_current_wait(reason, 1);
        CHECK(wait);
        scheduler.put_prev(0);
        return wait.value();
    }

    usize expire(u64 now)
    {
        std::array<u16, max_processes> due{};
        return scheduler.expire_deadlines(now, due);
    }
};

void remote_deadline()
{
    Fixture f;
    const auto ticket = f.park(f.process());
    static usize kicks = 0;
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
    {
        CHECK(cpu == 0);
        ++kicks;
    };
    {
        const smp::ScopedHostedCpu remote{1};
        f.scheduler.set_process_deadline(0, 100);
    }
    smp::return_work[0].begin();
    idle_window.begin();
    CHECK(idle_window.valid() && f.scheduler.earliest_deadline() == 100 && !kicks);
    CHECK(smp::return_work[0].try_idle());
    {
        const smp::ScopedHostedCpu remote{1};
        f.scheduler.set_process_deadline(1, 200);
        CHECK(!kicks && !smp::return_work[0].pending());
        CHECK(f.scheduler.arm_wait_deadline(ticket, 50));
        CHECK(smp::return_work[0].pending());
        f.scheduler.set_process_deadline(1, 40);
    }
    CHECK(kicks == 1 && !idle_window.valid());
    idle_window.end();
    idle_window.begin();
    CHECK(f.scheduler.earliest_deadline() == 40 && idle_window.valid());
    {
        const smp::ScopedHostedCpu remote{1};
        f.scheduler.set_process_deadline(1, 30);
    }
    CHECK(kicks == 2 && !idle_window.valid());
    idle_window.end();
    idle_window.begin();
    f.scheduler.set_process_deadline(1, 20);
    CHECK(!idle_window.valid() && kicks == 2);
    idle_window.end();

    // Race publication against the snapshot. A stale admitted target
    // requires a kick even if the arm finishes after the last check.
    constexpr usize rounds = 2000;
    std::barrier phase{2};
    std::thread writer(
        [&]
        {
            const smp::ScopedHostedCpu remote{1};
            for (usize i = 0; i < rounds; ++i)
            {
                phase.arrive_and_wait();
                f.scheduler.set_process_deadline(1, 10);
                phase.arrive_and_wait();
            }
        }
    );
    for (usize i = 0; i < rounds; ++i)
    {
        f.scheduler.set_process_deadline(1, 20);
        const auto previous = kicks;
        phase.arrive_and_wait();
        idle_window.begin();
        const auto seen = f.scheduler.earliest_deadline();
        const bool admitted = idle_window.valid();
        phase.arrive_and_wait();
        CHECK(seen == 10 || !admitted || kicks == previous + 1);
        idle_window.end();
    }
    writer.join();
    smp::detail::ipi_sender = nullptr;
    smp::cpu_record(0).ipi_pending.store(0);
}

// The secondary has parked. Only CPU 0's module wait can advance time.
void module_wait_deadline()
{
    Fixture f;
    const smp::ScopedHostedCpu cpu{0};
    const auto pid = f.process();
    const auto ticket = f.park(pid);
    static unsigned kicks{};
    smp::detail::ipi_sender = [](smp::CpuId id, u64) noexcept
    {
        CHECK(!id);
        ++kicks;
    };
    u64 now = 10;
    bool review = false;
    unsigned services = 0;
    const auto drive = [&](u64 limit, auto halt)
    {
        return user::native::wait_with_deadlines(
            f.scheduler,
            limit,
            [&] { return Result<u64>{now}; },
            [&] { return review; },
            [&]
            {
                CHECK(!idle_window.valid());
                ++services;
                f.expire(now);
            },
            halt
        );
    };
    CHECK(drive(
        never,
        [&](u64 target)
        {
            CHECK(target == never && idle_window.valid());
            const smp::ScopedHostedCpu remote{1};
            CHECK(f.scheduler.arm_wait_deadline(ticket, 80));
            CHECK(idle_window.cancelled() && kicks == 1);
            return true;
        }
    ));
    CHECK(drive(30, [](u64 target) { return target == 30; }));
    CHECK(drive(
        never,
        [&](u64 target)
        {
            CHECK(target == 80 && idle_window.valid());
            const smp::ScopedHostedCpu remote{1};
            CHECK(f.scheduler.arm_wait_deadline(ticket, 50));
            CHECK(idle_window.cancelled() && kicks == 2);
            return true;
        }
    ));
    CHECK(drive(
        never,
        [&](u64 target)
        {
            CHECK(target == 50 && !services);
            now = target;
            return true;
        }
    ));
    const auto no_halt = [](u64) { return false; };
    CHECK(drive(never, no_halt) && services == 1);
    CHECK(f.thread(pid).wait_registration.completion() == WaitCompletion::timeout);
    CHECK(f.thread(pid).state == ProcessState::runnable && f.thread(pid).queued_cpu != no_cpu);
    f.scheduler.set_process_deadline(1, 60);
    CHECK(drive(never, [](u64 target) { return target == 60; }));
    now = 60;
    CHECK(drive(never, no_halt) && services == 2 && f.scheduler.earliest_deadline() == never);
    review = true;
    CHECK(drive(never, no_halt) && services == 3);
    smp::detail::ipi_sender = nullptr;
    smp::cpu_record(0).ipi_pending.store(0);
    expect_clean_checks();
}

void housekeeping_crosses_deadline()
{
    Fixture f;
    const smp::ScopedHostedCpu cpu{0};
    const auto pid = f.process();
    const auto ticket = f.park(pid);
    CHECK(f.scheduler.arm_wait_deadline(ticket, 100));
    u64 clock = 99;
    const auto sample = [&]() -> Result<u64> { return clock; };
    const auto before = sample().value();
    CHECK(user::native::idle_before_deadline(f.scheduler.earliest_deadline(), sample));
    ++clock;
    CHECK(!user::native::idle_before_deadline(f.scheduler.earliest_deadline(), sample));
    CHECK(f.expire(before) == 0 && f.scheduler.wakes(WakeSource::timer) == 0);
    std::array<u16, max_processes> due{};
    usize count = 1;
    const auto now = user::native::expire_at_sample(f.scheduler, sample, due, count);
    CHECK(now && now.value() == 100 && count == 0 && f.scheduler.wakes(WakeSource::timer) == 1);
    CHECK(user::native::idle_before_deadline(f.scheduler.earliest_deadline(), sample));
    std::puts("crossed deadline: same-pass timer completions 0 -> 1, extra waits 1 -> 0");
}

// One deadline per wait (the earlier of two arms); completion removes it;
// expiry completes the wait as timed out and queues the parked thread; a
// stale or completed wait is not armed.
void scheduler_wait_deadlines()
{
    Fixture f;
    const smp::ScopedHostedCpu cpu{0};
    const auto pid = f.process();
    auto wait = f.park(pid);
    const auto key = f.key(pid);
    CHECK(f.scheduler.arm_wait_deadline(wait, 500));
    CHECK(f.scheduler.arm_wait_deadline(wait, 700)); // Later: the earlier stays.
    CHECK(f.scheduler.deadline_of(key) == 500 && f.scheduler.earliest_deadline() == 500);
    CHECK(f.scheduler.arm_wait_deadline(wait, 300)); // Earlier: it moves.
    CHECK(f.scheduler.deadline_of(key) == 300 && f.scheduler.earliest_deadline() == 300);
    CHECK(f.expire(299) == 0 && f.thread(pid).wait_registration.pending(wait));
    CHECK(f.expire(300) == 0);
    CHECK(f.thread(pid).wait_registration.completion() == WaitCompletion::timeout);
    CHECK(f.thread(pid).state == ProcessState::runnable && f.thread(pid).queued_cpu != no_cpu);
    CHECK(f.scheduler.deadline_of(key) == never && f.scheduler.earliest_deadline() == never);
    CHECK(f.scheduler.wakes(WakeSource::timer) == 1);
    // A completed wait cannot be armed; a completion removes the deadline.
    CHECK(!f.scheduler.arm_wait_deadline(wait, 900) && f.scheduler.earliest_deadline() == never);
    wait = f.park(pid);
    CHECK(f.scheduler.arm_wait_deadline(wait, 400));
    CHECK(f.scheduler.complete_wait(wait, WaitCompletion::ready));
    CHECK(f.scheduler.deadline_of(key) == never && f.scheduler.earliest_deadline() == never);
    // A wait cancelled without complete_wait (its registration directly) can
    // leave its key: the expiry's ticket then completes nothing.
    wait = f.park(pid);
    CHECK(f.scheduler.arm_wait_deadline(wait, 450));
    CHECK(f.scheduler.complete_wait(wait, WaitCompletion::cancelled));
    auto next = f.park(pid);
    CHECK(f.scheduler.arm_wait_deadline(next, 1000) && f.scheduler.deadline_of(key) == 1000);
    CHECK(f.expire(600) == 0 && f.thread(pid).wait_registration.pending(next));
    CHECK(f.scheduler.complete_wait(next, WaitCompletion::ready));
    expect_clean_checks();
}

// The retry action completes the wait as ready (a wait without a channel
// entry re-evaluates); the probe action leaves it pending, sets its probe and
// queues the parked thread so that its owner re-checks it (spec 4.3 A5).
void scheduler_actions()
{
    Fixture f;
    const smp::ScopedHostedCpu cpu{0};
    const auto pid = f.process();
    auto wait = f.park(pid, ThreadWaitReason::pipe_read);
    CHECK(f.scheduler.arm_wait_deadline(wait, 100, DeadlineAction::retry));
    CHECK(f.expire(100) == 0);
    CHECK(f.thread(pid).wait_registration.completion() == WaitCompletion::ready);
    CHECK(f.thread(pid).state == ProcessState::runnable);
    wait = f.park(pid, ThreadWaitReason::signal_wait);
    CHECK(f.scheduler.arm_wait_deadline(wait, 200, DeadlineAction::probe));
    CHECK(f.expire(200) == 0);
    const auto& thread = f.thread(pid);
    CHECK(thread.wait_registration.pending(wait) && thread.state == ProcessState::blocked);
    CHECK(thread.probe && thread.queued_cpu != no_cpu);
    // The probed pick admits it blocked; its owner then settles the wait.
    const auto picked = f.scheduler.pick(0);
    CHECK(picked && picked->probed && f.thread(pid).probe);
    f.scheduler.begin_probe(0);
    CHECK(!f.thread(pid).probe);
    CHECK(f.scheduler.complete_wait(wait, WaitCompletion::timeout));
    CHECK(f.scheduler.resume_current(0));
    f.scheduler.put_prev(0);
    // A probe of a wait that is not pending changes nothing.
    CHECK(!f.scheduler.probe_wait(wait));
    expect_clean_checks();
}

// Process keys (spec 4.6): the timer service's slots come back to the caller;
// more than one batch of due keys expire in one call.
void scheduler_process_keys()
{
    {
        Fixture many;
        const smp::ScopedHostedCpu cpu{0};
        for (usize i = 0; i < 300; ++i)
        {
            const auto ticket = many.park(many.process());
            CHECK(many.scheduler.arm_wait_deadline(ticket, 10));
        }
        CHECK(many.expire(10) == 0 && many.scheduler.earliest_deadline() == 10);
        CHECK(many.scheduler.wakes(WakeSource::timer) == 256);
        CHECK(many.expire(10) == 0 && many.scheduler.earliest_deadline() == never);
        CHECK(many.scheduler.wakes(WakeSource::timer) == 300);
    }
    Fixture f;
    const smp::ScopedHostedCpu cpu{0};
    for (usize slot = 0; slot < 8; ++slot)
    {
        f.scheduler.set_process_deadline(slot, 100 + slot);
    }
    f.scheduler.set_process_deadline(9, 50);
    f.scheduler.set_process_deadline(9, Heap::never); // Removed again.
    CHECK(f.scheduler.earliest_deadline() == 100);
    std::array<u16, max_processes> due{};
    CHECK(f.scheduler.expire_deadlines(103, due) == 4);
    std::sort(due.begin(), due.begin() + 4);
    CHECK(due[0] == 0 && due[1] == 1 && due[2] == 2 && due[3] == 3);
    CHECK(f.scheduler.earliest_deadline() == 104);
    CHECK(f.scheduler.expire_deadlines(1000, due) == 4 && f.scheduler.earliest_deadline() == never);
    // Multiple lock batches in a single pass.
    std::vector<ProcessId> pids;
    for (usize i = 0; i < 40; ++i)
    {
        pids.push_back(f.process());
    }
    for (usize parked = 0; parked < pids.size(); ++parked)
    {
        // Whichever is queued next: parked threads leave the queues.
        const auto picked = f.scheduler.pick(0);
        CHECK(picked);
        auto wait = f.scheduler.register_current_wait(ThreadWaitReason::deadline, 1);
        CHECK(wait && f.scheduler.arm_wait_deadline(wait.value(), 2000));
        f.scheduler.put_prev(0);
    }
    // Expired 5 ms late: the lateness is recorded (OK_SMP_WAKE deadline_late_max_us).
    CHECK(f.expire(2000 + 5'000'000) == 0 && f.scheduler.earliest_deadline() == never);
    for (const auto pid : pids)
    {
        CHECK(f.thread(pid).wait_registration.completion() == WaitCompletion::timeout);
    }
    CHECK(smp::evidence_max(&smp::EvidenceCpu::deadline_late_max_us) == 5000);
    // Continuous zero timers must not starve a later, nonzero expiration.
    for (usize slot = 0; slot + 1 < max_processes; ++slot)
    {
        f.scheduler.set_process_deadline(slot, 0);
    }
    constexpr u64 now = 3'000'000'000;
    f.scheduler.set_process_deadline(max_processes - 1, now);
    std::array<bool, max_processes> seen{};
    for (usize round = 0; round < 4; ++round)
    {
        f.scheduler.expire_wait_deadlines(now);
        CHECK(f.scheduler.earliest_deadline() == 0);
        CHECK(f.scheduler.expire_deadlines(now, due) == 256);
        for (usize i = 0; i < 256; ++i)
        {
            CHECK(!seen[due[i]]);
            seen[due[i]] = true;
            if (due[i] + 1u < max_processes)
            {
                f.scheduler.set_process_deadline(due[i], 0);
            }
        }
    }
    CHECK(seen.back());
    CHECK(smp::evidence_max(&smp::EvidenceCpu::deadline_late_max_us) == 5000);
    for (usize slot = 0; slot < max_processes; ++slot)
    {
        f.scheduler.set_process_deadline(slot, Heap::never);
    }
    CHECK(f.scheduler.earliest_deadline() == never);
    expect_clean_checks();
}

// Expiry against completion on host threads: CPU 1 expires a wait's deadline
// while CPU 0 completes the wait as ready. Exactly one of them completes it,
// the heap never keeps the key, and each round's thread is queued once.
// Rounds continue past the usual budget until both outcomes occurred
// (race_coverage.hpp).
void expiry_versus_completion()
{
    Fixture f;
    const auto pid = f.process();
    test::CoverageRounds rounds{20000, 200000};
    std::atomic<u64> armed{0}, started{0}, done{0}, nudged{0};
    std::atomic<bool> finished{false};
    WaitTicket shared{};
    std::atomic<usize> timeouts{0}, readies{0};
    std::thread expirer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (u64 round = 1;; ++round)
            {
                while (armed.load(std::memory_order_acquire) != round && !finished.load(std::memory_order_acquire))
                {
                    std::this_thread::yield();
                }
                if (armed.load(std::memory_order_acquire) != round)
                {
                    break;
                }
                started.store(round, std::memory_order_release);
                for (usize spin = 0; spin < (round % 5) * 30; ++spin)
                {
                    std::atomic_signal_fence(std::memory_order_seq_cst);
                }
                if (nudged.load(std::memory_order_relaxed) == round)
                {
                    test::nudge();
                }
                std::array<u16, max_processes> due{};
                CHECK(f.scheduler.expire_deadlines(round * 10, due) == 0);
                done.store(round, std::memory_order_release);
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (u64 round = 1; rounds.next(readies.load() > 0 && timeouts.load() > 0); ++round)
        {
            // A nudged extension round delays the expiry while no wait
            // completed ready, else the completion.
            const bool late = rounds.nudged();
            if (late && readies.load() == 0)
            {
                nudged.store(round, std::memory_order_relaxed);
            }
            f.run(pid);
            auto wait = f.scheduler.register_current_wait(ThreadWaitReason::deadline, round);
            CHECK(wait);
            shared = wait.value();
            CHECK(f.scheduler.arm_wait_deadline(shared, round * 10));
            f.scheduler.put_prev(0);
            armed.store(round, std::memory_order_release);
            // Odd rounds race the expiry as it starts; even ones complete at once.
            if (round % 2)
            {
                while (started.load(std::memory_order_acquire) != round)
                {
                    std::this_thread::yield();
                }
            }
            for (usize spin = 0; spin < (round % 4) * 20; ++spin)
            {
                std::atomic_signal_fence(std::memory_order_seq_cst);
            }
            if (late && readies.load() != 0)
            {
                test::nudge();
            }
            const bool won = f.scheduler.complete_wait(shared, WaitCompletion::ready);
            while (done.load(std::memory_order_acquire) != round)
            {
                std::this_thread::yield();
            }
            const auto completion = f.thread(pid).wait_registration.completion();
            CHECK(!f.thread(pid).wait_registration.pending(shared));
            CHECK(won == (completion == WaitCompletion::ready));
            (won ? readies : timeouts).fetch_add(1, std::memory_order_relaxed);
            CHECK(f.scheduler.earliest_deadline() == never);
            CHECK(f.thread(pid).state == ProcessState::runnable && f.thread(pid).queued_cpu != no_cpu);
        }
    }
    finished.store(true, std::memory_order_release);
    expirer.join();
    std::printf(
        "expiry_vs_completion rounds=%zu min_rounds=%zu ready=%zu timeout=%zu\n",
        rounds.rounds(),
        rounds.minimum(),
        readies.load(),
        timeouts.load()
    );
    std::fflush(stdout);
    CHECK(readies.load() + timeouts.load() == rounds.rounds() && readies.load() > 0 && timeouts.load() > 0);
    expect_clean_checks();
}
} // namespace

int main()
{
    heap_against_model();
    heap_capacity();
    remote_deadline();
    module_wait_deadline();
    housekeeping_crosses_deadline();
    scheduler_wait_deadlines();
    scheduler_actions();
    scheduler_process_keys();
    expiry_versus_completion();
    std::printf(
        "OK_DEADLINE_HEAP scope=model checks=%zu keys=%zu model_cpus=2 guest=0 hardware_smp=0\n",
        checks.load(),
        deadline_keys
    );
}
