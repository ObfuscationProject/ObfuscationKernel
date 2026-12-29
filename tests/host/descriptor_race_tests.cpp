// Files and IPC locks of smp-scaling WP5 (spec 3.6, 4.13) on the real spin
// locks (OK_HOSTED_LOCK_MODEL) with the lock-order checks on (OK_LOCK_DEBUG):
// a close racing a pinned read and a free call's pin drop, two threads
// reserving and publishing descriptor slots (the openat reservation), a pipe
// reader arming against a writer (no lost wake), and the AF_UNIX rights
// collection racing a send.
// Host threads stand in for CPUs; no AP starts, no IPI is sent and no guest
// runs (scope=model). Since WP7a the kernel runs these paths in free calls,
// without the big kernel lock: the racing sections run with the kernel's
// lock check armed (FreePaths), so a site that still needed the lock would
// count bkl_asserts, and the fine locks alone must keep them correct. WP7a
// adds a poll arm (watch_channel) against a wake and the last PTY read
// attempt keeping its input on a bad destination.
#include "../../src/user/linux_udp_original_ofd.hpp"
#include "../../src/user/tcp_immediate_operation.hpp"
#include "../../src/user/tcp_original_ofd.hpp"
#include "ok/fs/vfs.hpp"
#include "ok/net/native_udp.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/net/tcp_stream_checked.hpp"
#include "ok/posix/posix.hpp"
#include "ok/sched/scheduler.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/user/unix_pathname_wait.hpp"
#include "race_coverage.hpp"

#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <thread>
#include <vector>

#if !defined(OK_HOSTED_LOCK_MODEL)
#error "the descriptor races need the real spin locks"
#endif

namespace ok::sched
{
struct SchedulerIdentityTestAccess
{
    static OfdTableLock& table(SchedulerState& scheduler)
    {
        return scheduler.ofd_table_;
    }

    static PipeLock& pipe(SchedulerState& scheduler, u16 index)
    {
        return scheduler.pipe_locks_[index];
    }
};
} // namespace ok::sched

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

// The kernel lock check the runtime arms at start (require_bkl), for
// the racing sections of a model: they run as free calls do (WP7a).
class FreePaths
{
public:
    FreePaths()
    {
        smp::arm_bkl_checks();
    }

    ~FreePaths()
    {
        smp::bkl_checks_armed.store(false, std::memory_order_release);
    }

    FreePaths(const FreePaths&) = delete;
    FreePaths& operator=(const FreePaths&) = delete;
};

u64 bkl_asserts()
{
    u64 total = 0;
    for (const auto& cpu : smp::kernel_cpus)
    {
        total += cpu.bkl_asserts.load(std::memory_order_relaxed);
    }
    return total;
}

void expect_clean_checks()
{
    if (const auto asserts = bkl_asserts())
    {
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if (const char* site = smp::kernel_cpus[cpu].first_site.load(std::memory_order_relaxed))
            {
                std::fprintf(
                    stderr,
                    "bkl_asserts=%llu cpu %u first site %s\n",
                    static_cast<unsigned long long>(asserts),
                    static_cast<unsigned>(cpu),
                    site
                );
            }
        }
    }
    CHECK(bkl_asserts() == 0);
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        CHECK(smp::lock_violation_count(cpu) == 0);
    }
    CHECK(smp::check_total(smp::KernelCheck::held) == 0);
    CHECK(smp::check_total(smp::KernelCheck::class_rule) == 0);
    // A pipe endpoint count that differed from a scan of the table.
    CHECK(smp::check_total(smp::KernelCheck::audit_repairs) == 0);
}

// One gate per round: every party arrives, then all leave together.
class Barrier
{
public:
    explicit Barrier(usize parties)
        : parties_(parties)
    {
    }

    void arrive_and_wait()
    {
        const auto generation = generation_.load(std::memory_order_acquire);
        if (arrived_.fetch_add(1, std::memory_order_acq_rel) + 1 == parties_)
        {
            arrived_.store(0, std::memory_order_relaxed);
            generation_.store(generation + 1, std::memory_order_release);
            return;
        }
        while (generation_.load(std::memory_order_acquire) == generation)
        {
            std::this_thread::yield();
        }
    }

private:
    usize parties_;
    std::atomic<usize> arrived_{0};
    std::atomic<usize> generation_{0};
};

// Each side of a race waits a different, round-dependent time after the
// barrier, so both orders of the racing sections occur.
void delay(usize round, usize side)
{
    const usize units = side ? (round * 7 + 3) % 17 : round % 13;
    for (usize spin = 0; spin < units * 150; ++spin)
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
}

// Some rounds force the order of the two racing sections (round % 4 == 0:
// side 0 first; == 1: side 1 first) and the others race freely, so both
// orders occur however a loaded host schedules the threads.
class Order
{
public:
    // Before a side's racing section: waits while the other side goes first.
    void before(usize round, usize side)
    {
        const auto first = round % 4;
        if (first < 2 && first != side)
        {
            while (done_.load(std::memory_order_acquire) != round)
            {
                std::this_thread::yield();
            }
        }
    }

    // After the section the other side may have to wait for.
    void after(usize round, usize side)
    {
        if (round % 4 == side)
        {
            done_.store(round, std::memory_order_release);
        }
    }

private:
    std::atomic<usize> done_{~usize{0}};
};

struct Fixture
{
    std::unique_ptr<Scheduler> owned{std::make_unique<Scheduler>()};
    Scheduler& scheduler{*owned};
    arch::CpuContext context{arch::configured_arch_operations().make_kernel_context(0x1000, 0x8000)};
    usize baseline{};

    Fixture()
    {
        CHECK(scheduler.configure_cpus(cpus));
        CHECK(scheduler.set_online_cpus((1u << cpus) - 1));
        scheduler.set_native_userland(true);
        baseline = scheduler.open_description_count();
    }

    ProcessId process()
    {
        auto pid = scheduler.create_user_process("files", context);
        CHECK(pid);
        scheduler.find_thread(pid.value(), pid.value())->native_active = true;
        CHECK(scheduler.set_runnable(pid.value()));
        return pid.value();
    }

    ProcessResources& resources(ProcessId pid)
    {
        return scheduler.find(pid)->resources();
    }

    ThreadControlBlock& thread(ProcessId pid)
    {
        return *scheduler.find_thread(pid, pid);
    }

    void run(ProcessId pid, smp::CpuId cpu = 0)
    {
        const auto picked = scheduler.pick(cpu);
        CHECK(picked && picked->ref.pid == pid);
    }

    u16 description(ProcessId pid, i32 fd)
    {
        return resources(pid).files.entry(fd)->description;
    }

    // Without a process lookup (a lookup of a process that is on no CPU is
    // kernel-lock work, which FreePaths counts).
    u16 description(ProcessResources& owned, i32 fd)
    {
        return owned.files.entry(fd)->description;
    }
};

void shared_observers()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    const auto pid = f.process();
    auto& files = f.resources(pid);
    const auto pair = s.create_unix_socketpair(files);
    CHECK(pair);
    const auto [a, b] = pair.value();
    const auto id = f.description(files, a);
    auto* open = s.open_description(id);
    const auto locked = [](smp::LockStat stat, auto work)
    {
        const auto before = smp::lock_stat_total(stat, false);
        work();
        CHECK(smp::lock_stat_total(stat, false) > before);
    };
    locked(smp::LockStat::ofd_table, [&] { CHECK(s.open_description_count() == f.baseline + 2); });
    locked(smp::LockStat::ofd_table, [&] { CHECK(s.unix_endpoint_count() == 0); });
    // Overflow must unwind the snapshot under the same locks.
    open->references = ~usize{0};
    locked(
        smp::LockStat::ofd_table,
        [&]
        { locked(smp::LockStat::files, [&] { CHECK(s.fork_process(pid).status().code() == StatusCode::overflow); }); }
    );
    open->references = 1;

    // A send waiting to retain its rights must still exclude fd replacement.
    std::atomic<bool> done{};
    std::thread sender;
    {
        const OfdTableLock::Guard guard(SchedulerIdentityTestAccess::table(s));
        sender = std::thread(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                const std::byte byte{42};
                CHECK(s.send_unix_rights(files, b, {&byte, 1}, {&a, 1}));
                done.store(true);
            }
        );
        while (!(smp::cpu_mode(1) & smp::cpu_mode_spinning) && !done.load())
        {
            std::this_thread::yield();
        }
        CHECK(!done.load() && !files.files_lock.lock().try_lock());
    }
    sender.join();
    CHECK(s.close_descriptor(files, a));
    CHECK(s.close_descriptor(files, b));
    const auto other = f.process();
    {
        const smp::ScopedHostedCpu owner{1};
        CHECK(s.activate_thread(other, other, 1));
    }
    // An exit takes its own task lock and leaves the other CPU's slot alone.
    locked(smp::LockStat::task, [&] { CHECK(s.exit_process(pid, 0)); });
    CHECK(s.exit_process(other, 0).code() == StatusCode::busy);
    CHECK(s.current_pid(1) == other && f.resources(other).files.open_count() == 3);
    {
        const smp::ScopedHostedCpu owner{1};
        s.put_prev(1);
    }
    expect_clean_checks();
}

// Stop a pin drop after detachment, inside the wake's first ticket lookup.
// The peer's locked close must not make either channel available for reuse.
void closing_channels(bool stream)
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    auto& scheduler = f.scheduler;
    const auto create = [&]
    { return stream ? scheduler.create_unix_socketpair(resources) : scheduler.create_pipe(resources); };
    const auto files = smp::lock_stat_total(smp::LockStat::files, false);
    auto pair = create();
    CHECK(pair);
    // Two reservations and a single publication of both slots.
    CHECK(smp::lock_stat_total(smp::LockStat::files, false) - files == 3);
    const auto fds = pair.value();
    auto pin = scheduler.pin_descriptor(resources, fds[0], true);
    const auto first = pin.get()->pipe;
    const auto second = pin.get()->unix_write_pipe;
    CHECK(scheduler.close_descriptor(resources, fds[0]));
    f.run(pid);
    auto wait = scheduler.register_current_wait(ThreadWaitReason::pipe_read, first);
    CHECK(wait);
    auto owner = scheduler.pin(pid);
    std::atomic<bool> held{}, resume{}, done{};
    std::thread blocker(
        [&]
        {
            const smp::ScopedHostedCpu cpu{2};
            TaskGuard guard{*owner.slot()};
            held.store(true);
            while (!resume.load())
            {
                std::this_thread::yield();
            }
        }
    );
    while (!held.load())
    {
        std::this_thread::yield();
    }
    const FreePaths free_paths;
    std::thread release(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            CHECK(pin.reset());
            done.store(true);
        }
    );
    while (!(smp::cpu_mode(1) & smp::cpu_mode_spinning) && !done.load())
    {
        std::this_thread::yield();
    }
    CHECK(!done.load());
    {
        const smp::BklGuard guard;
        CHECK(scheduler.close_descriptor(resources, fds[1]));
    }
    auto next = create();
    CHECK(next);
    const auto* fresh = scheduler.open_description(f.description(resources, next.value()[0]));
    CHECK(
        fresh->pipe != first
        && (!stream || (fresh->pipe != second && fresh->unix_write_pipe != second && fresh->unix_write_pipe != first))
    );
    resume.store(true);
    blocker.join();
    release.join();
    CHECK(!scheduler.pipe_readiness(first) && (!stream || !scheduler.pipe_readiness(second)));
    CHECK(scheduler.pipe_readiness(fresh->pipe).value().writers);
    CHECK(!scheduler.wait_pending(wait.value()));
    auto reused = create();
    CHECK(reused);
    CHECK(scheduler.open_description(f.description(resources, reused.value()[0]))->pipe == first);
    for (const auto pair : {next.value(), reused.value()})
    {
        for (const auto fd : pair)
        {
            CHECK(scheduler.close_descriptor(resources, fd));
        }
    }
    CHECK(scheduler.open_description_count() == f.baseline);
    expect_clean_checks();
}

// The last external root of a self-reference can be a continuation pin.
// Each round stops the collector inside its scan, once it counted the pin,
// and drops the pin as the scan ends.
void collect_last_root()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& scheduler = f.scheduler;
    auto& resources = f.resources(f.process());
    const FreePaths free_paths;
    constexpr usize rounds = 2000;
    const auto spins = [](smp::CpuId cpu)
    {
        while (!(smp::cpu_mode(cpu) & smp::cpu_mode_spinning))
        {
            std::this_thread::yield();
        }
    };
    std::optional<PinnedDescription> pin;
    Barrier phase{3};
    std::thread collector(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize i = 0; i < rounds; ++i)
            {
                phase.arrive_and_wait();
                CHECK(scheduler.collect_unix_rights());
                phase.arrive_and_wait();
            }
        }
    );
    std::thread owner(
        [&]
        {
            const smp::ScopedHostedCpu cpu{2};
            for (usize i = 0; i < rounds; ++i)
            {
                phase.arrive_and_wait();
                spins(1);
                CHECK(pin->reset());
                phase.arrive_and_wait();
            }
        }
    );
    for (usize i = 0; i < rounds; ++i)
    {
        const auto pair = scheduler.create_unix_socketpair(resources);
        CHECK(pair);
        const auto [a, b] = pair.value();
        pin.emplace(scheduler.pin_descriptor(resources, a, true));
        const auto rights = pin->get()->pipe;
        const auto outgoing = pin->get()->unix_write_pipe;
        const std::byte byte{1};
        CHECK(scheduler.send_unix_rights(resources, b, {&byte, 1}, {&a, 1}));
        CHECK(scheduler.close_descriptor(resources, a));
        if (!i)
        {
            // Claim and final scan. No third hold to turn collection off.
            const auto before = smp::lock_stat_total(smp::LockStat::ofd_table, false);
            CHECK(scheduler.collect_unix_rights());
            CHECK(smp::lock_stat_total(smp::LockStat::ofd_table, false) - before <= 2);
            CHECK(!pin->release_unless_last());
        }
        {
            const PipeLock::Guard scan(SchedulerIdentityTestAccess::pipe(scheduler, rights));
            phase.arrive_and_wait();
            spins(1);
            spins(2);
        }
        phase.arrive_and_wait();
        std::byte out{};
        const auto eof = scheduler.read_pipe(outgoing, {&out, 1}, true);
        CHECK(eof && !eof.value());
        CHECK(scheduler.close_descriptor(resources, b));
        CHECK(scheduler.open_description_count() == f.baseline);
    }
    collector.join();
    owner.join();
    expect_clean_checks();
}

// While the parent changes the group, the job check must wait with tty
// held. Revocation must consult even an unrelated wait under its task lock.
void console_observation()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    auto init = s.create_init_process(arch::configured_arch_operations().make_user_context({0x400000, 0x800000}));
    CHECK(init);
    f.thread(1).native_active = true;
    CHECK(s.set_runnable(1));
    CHECK(s.activate_thread(1, 1));
    const auto login = s.fork_process(1);
    CHECK(login);
    auto epoch = s.claim_console(login.value());
    CHECK(epoch);
    CHECK(s.create_session(login.value()));
    CHECK(s.acquire_terminal(console_terminal_ref, *s.find(login.value()), true, AcquireMode::ioctl));
    auto child = s.fork_process(login.value());
    CHECK(child);
    auto id = child.value();
    s.console_terminal().termios.lflag |= tty::lflag::tostop;
    CHECK(s.terminal_job_facts(id, console_terminal_ref).in_foreground);
    std::atomic<bool> done{};
    TerminalJobFacts facts{};
    std::thread observer;
    {
        const TaskTableLock::Guard table(s.task_table_lock());
        observer = std::thread(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                facts = s.terminal_job_facts(id, console_terminal_ref);
                done.store(true);
            }
        );
        while (!(smp::cpu_mode(1) & smp::cpu_mode_spinning) && !done.load())
        {
            std::this_thread::yield();
        }
        CHECK(!done.load());
        CHECK(s.set_process_group(login.value(), id, id));
    }
    observer.join();
    CHECK(facts.is_ctty && facts.tostop && !facts.in_foreground && facts.pgrp == id);

    const auto unrelated = f.process();
    CHECK(s.activate_thread(unrelated, unrelated));
    auto pipe = s.register_current_wait(ThreadWaitReason::pipe_write, epoch.value());
    CHECK(pipe);
    s.put_prev(0);
    f.thread(id).native_active = true;
    CHECK(s.activate_thread(id, id));
    auto wait = s.register_current_wait(ThreadWaitReason::console_read, epoch.value());
    CHECK(wait);
    s.put_prev(0);
    auto owner = s.pin(unrelated);
    done.store(false);
    {
        TaskGuard guard{*owner.slot()};
        observer = std::thread(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                s.abort_console_input();
                done.store(true);
            }
        );
        while (!(smp::cpu_mode(1) & smp::cpu_mode_spinning) && !done.load())
        {
            std::this_thread::yield();
        }
        CHECK(!done.load());
    }
    observer.join();
    CHECK(s.wait_pending(pipe.value()));
    CHECK(f.thread(id).wait_registration.completion() == WaitCompletion::cancelled);
    expect_clean_checks();
}

// close vs pinned read (spec 3.6): one CPU pins the read end of a pipe (as a
// thread of a multi-threaded process does) and reads it, another closes that
// descriptor. The pin keeps the description live, with its node, pipe and
// endpoint count, until it goes; whoever drops the last reference retires it.
void close_versus_pinned_read()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    const FreePaths free_paths;
    constexpr usize rounds = 20000;
    Barrier barrier{2};
    std::atomic<usize> pinned_rounds{0}, read_bytes{0}, late_pins{0};
    Order order;
    std::array<i32, 2> fds{};
    u16 reader{}, pipe{};
    std::thread closer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                delay(round, 1);
                order.before(round, 1);
                CHECK(f.scheduler.close_descriptor(resources, fds[0]));
                order.after(round, 1);
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0; round < rounds; ++round)
        {
            auto created = f.scheduler.create_pipe(resources);
            CHECK(created);
            fds = created.value();
            reader = f.description(resources, fds[0]);
            pipe = f.scheduler.open_description(reader)->pipe;
            const std::byte byte{0x5a};
            CHECK(f.scheduler.write_pipe_fragment(pipe, {&byte, 1}, true));
            barrier.arrive_and_wait();
            delay(round, 0);
            order.before(round, 0);
            auto pinned = f.scheduler.pin_descriptor(resources, fds[0], true);
            // The closer may close the slot now, while the pin holds it.
            order.after(round, 0);
            if (pinned)
            {
                pinned_rounds.fetch_add(1, std::memory_order_relaxed);
                CHECK(pinned.referenced() && pinned.id() == reader);
                // Live while pinned, whatever the closer did meanwhile.
                for (int pass = 0; pass < 4; ++pass)
                {
                    CHECK(pinned->used && pinned->pipe == pipe && pinned->readable);
                    std::array<std::byte, 4> out{};
                    auto read = f.scheduler.read_pipe(pipe, out, true);
                    if (read)
                    {
                        read_bytes.fetch_add(read.value(), std::memory_order_relaxed);
                    }
                    auto ready = f.scheduler.pipe_readiness(pipe);
                    CHECK(ready && ready.value().readers && ready.value().writers);
                }
                CHECK(pinned.reset());
            }
            else
            {
                late_pins.fetch_add(1, std::memory_order_relaxed);
            }
            barrier.arrive_and_wait();
            // Both gone: the description is retired; the pipe goes with its writer.
            CHECK(
                !f.scheduler.open_description(reader) || f.scheduler.open_description(reader)->pipe != pipe
                || !f.scheduler.open_description(reader)->references
            );
            auto ready = f.scheduler.pipe_readiness(pipe);
            CHECK(ready && !ready.value().readers && ready.value().writers);
            CHECK(f.scheduler.close_descriptor(resources, fds[1]));
            CHECK(!f.scheduler.pipe_readiness(pipe));
            CHECK(f.scheduler.open_description_count() == f.baseline);
        }
    }
    closer.join();
    CHECK(pinned_rounds.load() > 0 && late_pins.load() > 0);
    expect_clean_checks();
    std::printf(
        "close_vs_pinned_read rounds=%zu pinned=%zu late=%zu read=%zu\n",
        rounds,
        pinned_rounds.load(),
        late_pins.load(),
        read_bytes.load()
    );
}

// A free syscall's pin dropped against a sibling's close (smp-scaling WP6,
// entry.cpp drop_route_pin): release_unless_last drops a reference that is
// not the description's last; a last one stays with the pin until reset(),
// which since WP7a runs that release without the kernel lock too: the model
// runs with the kernel-lock check armed (FreePaths), so a release site that
// still needed the lock would count bkl_asserts. Either order retires the
// description exactly once. Rounds continue past the usual budget until both
// orders occurred (race_coverage.hpp).
void close_versus_pin_drop()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    const FreePaths free_paths;
    test::CoverageRounds rounds{20000, 200000};

    // A round's plan, published by CPU 0 before the round's first gate.
    enum : u8
    {
        run = 1,
        dropper_late = 2, // CPU 0 is nudged before it drops the pin.
        closer_late = 4,  // CPU 1 is nudged before it closes.
    };

    std::atomic<u8> plan{0};
    Barrier barrier{2};
    std::atomic<usize> dropped{0}, kept{0};
    Order order;
    std::array<i32, 2> fds{};
    std::thread closer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0;; ++round)
            {
                barrier.arrive_and_wait();
                const auto step = plan.load(std::memory_order_acquire);
                if (!(step & run))
                {
                    break;
                }
                delay(round, 1);
                if (step & closer_late)
                {
                    test::nudge();
                }
                order.before(round, 1);
                CHECK(f.scheduler.close_descriptor(resources, fds[0]));
                order.after(round, 1);
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0;; ++round)
        {
            const bool more = rounds.next(dropped.load() > 0 && kept.load() > 0);
            // A nudged extension round delays the drop while the close never
            // came first, else the close.
            u8 step = more ? run : 0;
            if (rounds.nudged())
            {
                step |= kept.load() == 0 ? dropper_late : closer_late;
            }
            plan.store(step, std::memory_order_release);
            if (!more)
            {
                barrier.arrive_and_wait();
                break;
            }
            auto created = f.scheduler.create_pipe(resources);
            CHECK(created);
            fds = created.value();
            const auto reader = f.description(resources, fds[0]);
            auto pinned = f.scheduler.pin_descriptor(resources, fds[0], true);
            CHECK(pinned && pinned.referenced() && pinned.id() == reader);
            barrier.arrive_and_wait();
            delay(round, 0);
            if (step & dropper_late)
            {
                test::nudge();
            }
            order.before(round, 0);
            const bool gone = pinned.release_unless_last();
            order.after(round, 0);
            if (gone)
            {
                CHECK(!pinned && !pinned.referenced());
                dropped.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                // The close came first: the pin holds the last reference and
                // the description is still live until the reset, which
                // releases it without the kernel lock.
                CHECK(pinned && pinned.referenced() && pinned->used && pinned->references == 1);
                CHECK(f.scheduler.open_description(reader) == pinned.get());
                CHECK(pinned.reset());
                kept.fetch_add(1, std::memory_order_relaxed);
            }
            barrier.arrive_and_wait();
            CHECK(f.scheduler.close_descriptor(resources, fds[1]));
            CHECK(f.scheduler.open_description_count() == f.baseline);
        }
    }
    closer.join();
    std::printf(
        "close_vs_pin_drop rounds=%zu min_rounds=%zu dropped=%zu kept=%zu\n",
        rounds.rounds(),
        rounds.minimum(),
        dropped.load(),
        kept.load()
    );
    std::fflush(stdout);
    CHECK(dropped.load() > 0 && kept.load() > 0);
    expect_clean_checks();
}

// Two threads opening at once (spec 4.13): each reserves the lowest free
// slot under the files lock, does its (here empty) path work, and publishes.
// They never get the same slot, and neither publication overwrites the other.
void two_thread_openat()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    constexpr usize rounds = 20000;
    Barrier barrier{2};
    std::array<i32, 2> got{};
    std::atomic<usize> collisions{0}, swapped{0};
    Order order;
    const auto open_one = [&](usize who, usize round)
    {
        delay(round, who);
        order.before(round, who);
        auto slot = f.scheduler.reserve_descriptor_slot(resources);
        CHECK(slot);
        order.after(round, who);
        delay(round + 5, 1 - who);
        auto description = f.scheduler.allocate_description({});
        CHECK(description);
        auto reserved = slot.value();
        if (who)
        {
            constexpr auto transfer = sched::SchedulerState::DescriptorReference::transfer;
            CHECK(f.scheduler.retain_description(description.value()));
            auto stale = reserved;
            ++stale.token;
            CHECK(
                f.scheduler.install_reserved_descriptor(resources, stale, description.value(), false, transfer).code()
                == StatusCode::busy
            );
            CHECK(f.scheduler.open_description(description.value())->references == 1);
            CHECK(f.scheduler.install_reserved_descriptor(resources, reserved, description.value(), false, transfer));
        }
        else
        {
            CHECK(f.scheduler.install_reserved_descriptor(resources, reserved, description.value()));
        }
        got[who] = slot.value().fd;
    };
    std::thread second(
        [&]
        {
            const smp::ScopedHostedCpu cpu{2};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                open_one(1, round);
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0; round < rounds; ++round)
        {
            barrier.arrive_and_wait();
            open_one(0, round);
            barrier.arrive_and_wait();
            if (got[0] == got[1])
            {
                collisions.fetch_add(1);
            }
            CHECK(got[0] != got[1]);
            if (got[0] > got[1])
            {
                swapped.fetch_add(1);
            }
            for (const auto fd : got)
            {
                const auto* slot = resources.files.entry(fd);
                CHECK(slot && slot->used && !slot->reservation && slot->open->references == 1);
                CHECK(f.scheduler.close_descriptor(resources, fd));
            }
            CHECK(f.scheduler.open_description_count() == f.baseline);
        }
    }
    second.join();
    CHECK(collisions.load() == 0 && swapped.load() > 0 && swapped.load() < rounds);
    expect_clean_checks();
    std::printf("two_thread_openat rounds=%zu second_first=%zu\n", rounds, swapped.load());
}

// Pipe no-lost-wake (spec 4.3 A1): a reader that found the pipe empty arms
// under the pipe lock (arm_pipe_wait rechecks there); a writer adds a byte
// under the same lock and wakes the channel. Either the arm's recheck saw the
// byte (the wait completes at once) or the writer's wake found the entry.
void pipe_no_lost_wake()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    auto created = f.scheduler.create_pipe(resources);
    CHECK(created);
    const auto pipe = f.scheduler.open_description(f.description(pid, created.value()[0]))->pipe;
    const auto& owner = f.thread(pid);
    const FreePaths free_paths;
    constexpr usize rounds = 20000;
    Barrier barrier{2};
    std::atomic<usize> lost{0}, read_first{0};
    Order order;
    std::thread writer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                delay(round, 1);
                order.before(round, 1);
                const std::byte byte{0x21};
                CHECK(f.scheduler.write_pipe_fragment(pipe, {&byte, 1}, true));
                order.after(round, 1);
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0; round < rounds; ++round)
        {
            f.run(pid);
            barrier.arrive_and_wait();
            delay(round, 0);
            order.before(round, 0);
            std::array<std::byte, 1> out{};
            auto read = f.scheduler.read_pipe(pipe, out, true);
            std::optional<WaitTicket> ticket;
            if (read)
            {
                read_first.fetch_add(1, std::memory_order_relaxed);
            }
            else
            {
                CHECK(read.status().code() == StatusCode::would_block);
                auto armed = f.scheduler.arm_pipe_wait(ThreadWaitReason::pipe_read, pipe);
                CHECK(armed);
                ticket = armed.value();
            }
            order.after(round, 0);
            f.scheduler.put_prev(0);
            barrier.arrive_and_wait();
            if (ticket)
            {
                const auto& thread = owner;
                if (thread.wait_registration.pending(*ticket))
                {
                    lost.fetch_add(1);
                }
                CHECK(
                    !thread.wait_registration.pending(*ticket)
                    && thread.wait_registration.completion() == WaitCompletion::ready
                );
                // The completed reader takes its byte.
                f.run(pid);
                f.scheduler.settle_wait_links(0);
                CHECK(f.scheduler.read_pipe(pipe, out, true));
                f.scheduler.put_prev(0);
            }
            auto ready = f.scheduler.pipe_readiness(pipe);
            CHECK(ready && ready.value().buffered == 0);
        }
    }
    writer.join();
    CHECK(lost.load() == 0 && read_first.load() > 0 && read_first.load() < rounds);
    CHECK(f.scheduler.wait_channels().linked(static_cast<u8>(ThreadWaitReason::pipe_read), pipe) == 0);
    for (const auto fd : created.value())
    {
        CHECK(f.scheduler.close_descriptor(resources, fd));
    }
    expect_clean_checks();
    std::printf(
        "pipe_no_lost_wake rounds=%zu read_first=%zu armed=%zu lost=0\n",
        rounds,
        read_first.load(),
        rounds - read_first.load()
    );
}

// Housekeeping without the waiter's task lock (prune_pipe_writes and the
// syscall-origin checks) looks at a wait while a free call on another CPU
// completes it. A waker changes the registration, state, reason and key
// together under that lock, so every look finds the wait pending or completed,
// never replaced: a wait taken for a stale one restarts its call, and a
// blocked write would send its first bytes twice.
void wake_versus_observation()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    auto created = f.scheduler.create_pipe(resources);
    CHECK(created);
    const auto pipe = f.scheduler.open_description(f.description(pid, created.value()[0]))->pipe;
    const auto* process = f.scheduler.find(pid);
    const auto& owner = f.thread(pid);
    CHECK(process);
    const FreePaths free_paths;
    constexpr usize rounds = 20000;
    Barrier barrier{3};
    WaitTicket ticket{};
    std::atomic<usize> pending{0}, stale{0};
    std::thread writer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                delay(round, 1);
                const std::byte byte{0x21};
                CHECK(f.scheduler.write_pipe_fragment(pipe, {&byte, 1}, true));
                barrier.arrive_and_wait();
            }
        }
    );
    std::thread housekeeping(
        [&]
        {
            const smp::ScopedHostedCpu cpu{2};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                for (;;)
                {
                    const auto snapshot = f.scheduler.wait_snapshot(*process, owner);
                    CHECK(snapshot.ticket == ticket && snapshot.wait_class == WaitClass::interruptible);
                    CHECK(snapshot.reason == ThreadWaitReason::pipe_read && snapshot.key == pipe);
                    CHECK(
                        snapshot.active ? snapshot.view == SchedulerState::WaitView::parked
                                        : snapshot.runnable() && snapshot.completion == WaitCompletion::ready
                    );
                    const auto seen =
                        f.scheduler.observe_wait(*process, owner, ticket, ThreadWaitReason::pipe_read, pipe);
                    if (!seen)
                    {
                        stale.fetch_add(1, std::memory_order_relaxed);
                        break;
                    }
                    if (*seen != WaitCompletion::none)
                    {
                        CHECK(*seen == WaitCompletion::ready);
                        break;
                    }
                    pending.fetch_add(1, std::memory_order_relaxed);
                }
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0; round < rounds; ++round)
        {
            f.run(pid);
            auto armed = f.scheduler.arm_pipe_wait(ThreadWaitReason::pipe_read, pipe);
            CHECK(armed);
            ticket = armed.value();
            f.scheduler.settle_park(0, WaitClass::interruptible, false);
            f.scheduler.put_prev(0);
            // Another channel, or an older ticket, is not this wait.
            CHECK(!f.scheduler.observe_wait(*process, owner, ticket, ThreadWaitReason::pipe_write, pipe));
            auto older = ticket;
            --older.generation;
            CHECK(!f.scheduler.observe_wait(*process, owner, older, ThreadWaitReason::pipe_read, pipe));
            barrier.arrive_and_wait();
            barrier.arrive_and_wait();
            f.run(pid);
            f.scheduler.settle_wait_links(0);
            std::array<std::byte, 1> out{};
            CHECK(f.scheduler.read_pipe(pipe, out, true));
            f.scheduler.put_prev(0);
        }
    }
    writer.join();
    housekeeping.join();
    CHECK(stale.load() == 0 && pending.load() > 0);
    for (const auto fd : created.value())
    {
        CHECK(f.scheduler.close_descriptor(resources, fd));
    }
    expect_clean_checks();
    std::printf("wake_versus_observation rounds=%zu pending=%zu stale=0\n", rounds, pending.load());
}

// The generator observed an armed wait. Race its probe against put_prev,
// then inspect a ready receive while its owner is picked.
void probe_versus_park()
{
    Fixture f;
    const auto pid = f.process();
    auto& owner = f.thread(pid);
    auto& process = *f.scheduler.find(pid);
    constexpr usize rounds = 4000;
    Barrier barrier{2};
    Order order;
    std::thread generator(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                const auto wait = f.scheduler.wait_snapshot(process, owner);
                CHECK(wait.view == SchedulerState::WaitView::armed && wait.wait_class == WaitClass::interruptible);
                barrier.arrive_and_wait();
                order.before(round, 1);
                CHECK(f.scheduler.probe_wait(wait.ticket, true));
                order.after(round, 1);
                barrier.arrive_and_wait();
                barrier.arrive_and_wait();
                for (unsigned i = 0; i < 8; ++i)
                {
                    const auto ready = f.scheduler.wait_snapshot(process, owner);
                    CHECK(ready.runnable() && ready.ticket == wait.ticket && ready.completion == WaitCompletion::ready);
                }
                barrier.arrive_and_wait();
            }
        }
    );
    const smp::ScopedHostedCpu cpu{0};
    WaitTicket ticket{};
    for (usize round = 0; round < rounds; ++round)
    {
        f.run(pid);
        auto armed = f.scheduler.register_current_wait(ThreadWaitReason::udp_receive, 1);
        CHECK(armed);
        CHECK(!f.scheduler.probe_wait(ticket, true));
        ticket = armed.value();
        f.scheduler.settle_park(0, WaitClass::interruptible, false);
        barrier.arrive_and_wait();
        barrier.arrive_and_wait();
        order.before(round, 0);
        f.scheduler.put_prev(0);
        order.after(round, 0);
        barrier.arrive_and_wait();
        CHECK(owner.probe && owner.queued_cpu != no_cpu);
        CHECK(f.scheduler.complete_wait(ticket, WaitCompletion::ready));
        barrier.arrive_and_wait();
        f.run(pid);
        barrier.arrive_and_wait();
        f.scheduler.settle_wait_links(0);
        f.scheduler.put_prev(0);
    }
    generator.join();
    process.set_state(ProcessState::zombie);
    CHECK(!f.scheduler.observe_wait(process, owner, ticket, ThreadWaitReason::udp_receive, 1));
    process.set_state(ProcessState::runnable);
    owner.state = ProcessState::exited;
    CHECK(!f.scheduler.observe_wait(process, owner, ticket, ThreadWaitReason::udp_receive, 1));
    expect_clean_checks();
    std::printf("probe_versus_park rounds=%zu lost=0\n", rounds);
}

// The AF_UNIX rights collection against a send (spec 4.13): one CPU passes
// the read end of a pipe over a socket pair, another closes the receiving
// socket and the passed descriptor, a third runs the collection. A right
// stays in flight on a seed pair the whole time (reachable, never collected),
// so every release runs the collection too: the collection's graph build
// races the send's single ofd_table -> pipe hold. The send either fails (peer
// gone) or queues the right; a right left on a stream nobody can read is
// collected. Every round ends with the table and the pipes as they were.
void unix_gc_versus_send()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    const FreePaths free_paths;
    constexpr usize rounds = 10000;
    // The seed: a pipe's read end in flight on a live pair.
    auto seed = f.scheduler.create_unix_socketpair(resources);
    auto seed_pipe = f.scheduler.create_pipe(resources);
    CHECK(seed && seed_pipe);
    {
        const std::byte payload{0x5a};
        const std::array<i32, 1> rights{seed_pipe.value()[0]};
        CHECK(f.scheduler.send_unix_rights(resources, seed.value()[0], {&payload, 1}, rights));
    }
    const auto baseline = f.scheduler.open_description_count();
    Barrier barrier{3};
    std::array<i32, 2> sockets{}, pipe_fds{};
    std::atomic<usize> sent{0}, refused{0}, collections{0};
    Order order;
    std::thread collector(
        [&]
        {
            const smp::ScopedHostedCpu cpu{2};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                delay(round, round & 1);
                CHECK(f.scheduler.collect_unix_rights());
                collections.fetch_add(1, std::memory_order_relaxed);
                barrier.arrive_and_wait();
            }
        }
    );
    std::thread closer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                delay(round, 1);
                order.before(round, 1);
                CHECK(f.scheduler.close_descriptor(resources, sockets[1]));
                CHECK(f.scheduler.close_descriptor(resources, pipe_fds[0]));
                order.after(round, 1);
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0; round < rounds; ++round)
        {
            auto pair = f.scheduler.create_unix_socketpair(resources);
            auto pipe = f.scheduler.create_pipe(resources);
            CHECK(pair && pipe);
            sockets = pair.value();
            pipe_fds = pipe.value();
            const auto passed_pipe = f.scheduler.open_description(f.description(resources, pipe_fds[0]))->pipe;
            barrier.arrive_and_wait();
            delay(round, 0);
            order.before(round, 0);
            const std::byte payload{0x7e};
            const std::array<i32, 1> rights{pipe_fds[0]};
            auto result = f.scheduler.send_unix_rights(resources, sockets[0], {&payload, 1}, rights);
            order.after(round, 0);
            (result ? sent : refused).fetch_add(1, std::memory_order_relaxed);
            barrier.arrive_and_wait();
            CHECK(f.scheduler.close_descriptor(resources, sockets[0]));
            CHECK(f.scheduler.close_descriptor(resources, pipe_fds[1]));
            // Nothing of the round is left: no description, no right, no
            // buffer; the seed's right is still in flight.
            CHECK(f.scheduler.open_description_count() == baseline);
            CHECK(!f.scheduler.pipe_readiness(passed_pipe));
        }
    }
    closer.join();
    collector.join();
    CHECK(sent.load() > 0 && refused.load() > 0 && collections.load() == rounds);
    // The seed pair and its pipe go; the right in flight is collected with them.
    for (const auto fd : {seed.value()[0], seed.value()[1], seed_pipe.value()[0], seed_pipe.value()[1]})
    {
        CHECK(f.scheduler.close_descriptor(resources, fd));
    }
    CHECK(f.scheduler.open_description_count() == f.baseline);
    expect_clean_checks();
    std::printf(
        "unix_gc_vs_send rounds=%zu sent=%zu refused=%zu collections=%zu\n",
        rounds,
        sent.load(),
        refused.load(),
        collections.load()
    );
}

// tty commit retry (spec 4.13): two CPUs read one PTY master as prepare
// (tty lock), copy-out (no lock) and commit (tty lock, revision check) while
// a third writes the slave. A reader whose preview another reader overtook
// fails its commit and prepares again; every byte is read exactly once, each
// read a contiguous run of what was written.
void tty_commit_retry()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    const smp::ScopedHostedCpu boot{0};
    auto prepared = f.scheduler.prepare_pty_pair(pid, 0x0800u);
    CHECK(prepared);
    CHECK(prepared.value().validate());
    prepared.value().publish_checked();
    const auto fds = prepared.value().descriptors();
    const auto master = f.description(pid, fds[0]);
    const auto slave = f.description(pid, fds[1]);
    const auto endpoint = f.scheduler.open_description(master)->pty_endpoint;
    const FreePaths free_paths;
    constexpr usize total = 200000;
    // Printable bytes only: output processing changes nothing else.
    const auto value = [](usize position) { return static_cast<std::byte>(32 + position % 95); };
    std::atomic<usize> read{0}, copies{0}, reads{0}, broken{0};
    std::vector<std::thread> readers;
    for (smp::CpuId cpu = 1; cpu <= 2; ++cpu)
    {
        readers.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu hosted{cpu};
                std::array<std::byte, 7> out{};
                while (read.load(std::memory_order_acquire) < total)
                {
                    usize staged = 0;
                    auto got = f.scheduler.read_pty_prepared(
                        master,
                        endpoint,
                        out.size(),
                        false,
                        {},
                        [&](std::span<const std::byte> bytes) -> Status
                        {
                            copies.fetch_add(1, std::memory_order_relaxed);
                            for (usize index = 0; index < bytes.size(); ++index)
                            {
                                out[index] = bytes[index];
                            }
                            staged = bytes.size();
                            return {};
                        },
                        [](usize) { return true; }
                    );
                    if (!got)
                    {
                        if (got.status().code() != StatusCode::would_block)
                        {
                            std::fprintf(
                                stderr,
                                "pty read: %u %.*s\n",
                                static_cast<unsigned>(got.status().code()),
                                static_cast<int>(got.status().message().size()),
                                got.status().message().data()
                            );
                        }
                        CHECK(got.status().code() == StatusCode::would_block);
                        std::this_thread::yield();
                        continue;
                    }
                    CHECK(got.value() == staged && staged != 0);
                    // A contiguous run of the written sequence.
                    for (usize index = 1; index < staged; ++index)
                    {
                        if ((std::to_integer<usize>(out[index]) - 32)
                            != (std::to_integer<usize>(out[index - 1]) - 32 + 1) % 95)
                        {
                            broken.fetch_add(1);
                        }
                    }
                    reads.fetch_add(1, std::memory_order_relaxed);
                    read.fetch_add(staged, std::memory_order_acq_rel);
                }
            }
        );
    }
    std::array<std::byte, 64> chunk{};
    for (usize written = 0; written < total;)
    {
        const auto count = total - written < chunk.size() ? total - written : chunk.size();
        for (usize index = 0; index < count; ++index)
        {
            chunk[index] = value(written + index);
        }
        auto result = f.scheduler.write_pty_description(slave, {chunk.data(), count});
        if (result)
        {
            written += result.value();
        }
        else
        {
            CHECK(result.status().code() == StatusCode::would_block);
            std::this_thread::yield();
        }
    }
    for (auto& thread : readers)
    {
        thread.join();
    }
    CHECK(read.load() == total && broken.load() == 0);
    // A preview another read overtook fails its commit (busy), whatever the
    // host's scheduling did above: stage four bytes, take two, commit.
    const std::array<std::byte, 8> eight{
        std::byte{'a'},
        std::byte{'b'},
        std::byte{'c'},
        std::byte{'d'},
        std::byte{'e'},
        std::byte{'f'},
        std::byte{'g'},
        std::byte{'h'}
    };
    CHECK(f.scheduler.write_pty_description(slave, eight));
    std::array<std::byte, 8> staged{};
    std::optional<Scheduler::PreparedPtyRead> preview;
    auto planned = f.scheduler.stage_pty_read(master, endpoint, 4, false, {}, staged, &preview);
    CHECK(planned && planned.value() == 4 && preview && staged[0] == std::byte{'a'});
    std::array<std::byte, 2> two{};
    CHECK(f.scheduler.read_pty_description(master, two) && two[1] == std::byte{'b'});
    auto stale = f.scheduler.commit_pty_read(*preview);
    CHECK(!stale && stale.status().code() == StatusCode::busy);
    preview->cancel();
    // The retrying read then gets the bytes after the overtaking read's.
    auto retried = f.scheduler.read_pty_prepared(
        master,
        endpoint,
        6,
        false,
        {},
        [&](std::span<const std::byte> bytes)
        {
            CHECK(bytes.size() == 6 && bytes[0] == std::byte{'c'} && bytes[5] == std::byte{'h'});
            return Status{};
        },
        [](usize) { return true; }
    );
    CHECK(retried && retried.value() == 6);
    for (const auto fd : fds)
    {
        CHECK(f.scheduler.close_descriptor(resources, fd));
    }
    expect_clean_checks();
    std::printf(
        "tty_commit_retry bytes=%zu reads=%zu retried_copies=%zu\n",
        total,
        reads.load(),
        copies.load() - reads.load()
    );
}

// RAM rename vs lookup (spec 4.13): with the namespace gate shared, one CPU
// moves a directory between two parents while two others resolve both paths
// and name what they found. The ram_topology lock makes the rename atomic:
// a lookup finds the directory under exactly the name it asked for, and its
// path from the root is always one of the two whole names.
void ram_rename_versus_lookup()
{
    auto vfs = std::make_unique<fs::VirtualFileSystem>();
    {
        const smp::ScopedHostedCpu boot{0};
        CHECK(vfs->create("/a", fs::NodeType::directory));
        CHECK(vfs->create("/b", fs::NodeType::directory));
        CHECK(vfs->create("/a/d", fs::NodeType::directory));
    }
    // Renames continue past the usual budget until lookups both found and
    // missed the directory (race_coverage.hpp).
    test::CoverageRounds renames{20000, 200000};
    std::atomic<bool> stop{false};
    std::atomic<usize> found{0}, missed{0}, moved{0};
    std::vector<std::thread> lookers;
    for (smp::CpuId cpu = 2; cpu <= 3; ++cpu)
    {
        lookers.emplace_back(
            [&, cpu]
            {
                const smp::ScopedHostedCpu hosted{cpu};
                const std::array<std::string_view, 2> paths{"/a/d", "/b/d"};
                for (usize pass = 0; !stop.load(std::memory_order_acquire); ++pass)
                {
                    const auto path = paths[(pass + cpu) % 2];
                    auto resolved = vfs->resolve({}, path);
                    if (!resolved)
                    {
                        CHECK(resolved.status().code() == StatusCode::not_found);
                        missed.fetch_add(1, std::memory_order_relaxed);
                        continue;
                    }
                    auto reference = std::move(resolved.value());
                    auto named = vfs->directory_path(*reference.node(), reference.handle().mount_id);
                    if (!named)
                    {
                        // Moved between the walk and its re-resolution: not torn.
                        CHECK(named.status().code() == StatusCode::not_found);
                        moved.fetch_add(1, std::memory_order_relaxed);
                    }
                    else
                    {
                        // Moved on since the lookup is fine; a torn name is not.
                        CHECK(named.value().view() == "/a/d" || named.value().view() == "/b/d");
                        found.fetch_add(1, std::memory_order_relaxed);
                    }
                    CHECK(reference.release());
                }
            }
        );
    }
    {
        const smp::ScopedHostedCpu cpu{1};
        while (renames.next(found.load() > 0 && missed.load() > 0))
        {
            CHECK(vfs->rename("/a/d", "/b/d"));
            // A nudged extension round lets the lookers run mid-move.
            if (renames.nudged())
            {
                test::nudge();
            }
            CHECK(vfs->rename("/b/d", "/a/d"));
        }
        stop.store(true, std::memory_order_release);
    }
    for (auto& thread : lookers)
    {
        thread.join();
    }
    std::printf(
        "ram_rename_vs_lookup renames=%zu min_renames=%zu found=%zu missed=%zu moved=%zu\n",
        2 * renames.rounds(),
        2 * renames.minimum(),
        found.load(),
        missed.load(),
        moved.load()
    );
    std::fflush(stdout);
    {
        const smp::ScopedHostedCpu boot{0};
        CHECK(vfs->resolve({}, "/a/d") && !vfs->resolve({}, "/b/d"));
    }
    CHECK(found.load() > 0 && missed.load() > 0);
    expect_clean_checks();
}

// Atomic O_APPEND (spec 4.13, Node::append): two CPUs append 8-byte records
// to one RAM file through the node, as two descriptions' O_APPEND writes do.
// Each append reads the end and writes under one node lock hold: no record
// is torn or overwritten, and each returned offset is its record's.
void append_versus_append()
{
    auto vfs = std::make_unique<fs::VirtualFileSystem>();
    fs::Node* node{};
    {
        const smp::ScopedHostedCpu boot{0};
        CHECK(vfs->create("/log", fs::NodeType::regular));
        node = vfs->lookup("/log");
        CHECK(node);
    }
    constexpr usize records = fs::max_file_data / 8 / 2;
    std::array<std::array<usize, records>, 2> offsets{};
    std::vector<std::thread> writers;
    for (usize side = 0; side < 2; ++side)
    {
        writers.emplace_back(
            [&, side]
            {
                const smp::ScopedHostedCpu hosted{static_cast<smp::CpuId>(side + 1)};
                std::array<std::byte, 8> record{};
                for (usize index = 0; index < records; ++index)
                {
                    record.fill(static_cast<std::byte>(side ? 0xb0 + index % 16 : 0x10 + index % 16));
                    auto appended = node->append(record);
                    CHECK(appended && appended.value() % 8 == 0);
                    offsets[side][index] = appended.value();
                }
            }
        );
    }
    for (auto& thread : writers)
    {
        thread.join();
    }
    const smp::ScopedHostedCpu boot{0};
    auto metadata = node->query_metadata();
    CHECK(metadata && metadata.value().size == 2 * records * 8);
    for (usize side = 0; side < 2; ++side)
    {
        for (usize index = 0; index < records; ++index)
        {
            auto bytes = node->read(offsets[side][index], 8);
            CHECK(bytes && bytes.value().size == 8);
            const auto expected = static_cast<std::byte>(side ? 0xb0 + index % 16 : 0x10 + index % 16);
            for (usize at = 0; at < 8; ++at)
            {
                CHECK(bytes.value().data[at] == expected);
            }
        }
    }
    expect_clean_checks();
    std::printf("append_vs_append records=%zu size=%zu\n", 2 * records, metadata.value().size);
}
} // namespace

// The last PTY read attempt keeps its input on a bad destination (WP7a,
// spec 4.13): seven commits are overtaken (a slave write lands between each
// preview and its commit), and before the eighth, which dequeues while it
// stages, the destination check fails. The read fails EFAULT and nothing is
// consumed: a later read gets every byte, the late ones included.
void tty_last_attempt_keeps_input()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    const smp::ScopedHostedCpu boot{0};
    auto prepared = f.scheduler.prepare_pty_pair(pid, 0x0800u);
    CHECK(prepared && prepared.value().validate());
    prepared.value().publish_checked();
    const auto fds = prepared.value().descriptors();
    const auto master = f.description(pid, fds[0]);
    const auto slave = f.description(pid, fds[1]);
    const auto endpoint = f.scheduler.open_description(master)->pty_endpoint;
    const FreePaths free_paths;
    const std::array<std::byte, 4> head{std::byte{'w'}, std::byte{'x'}, std::byte{'y'}, std::byte{'z'}};
    CHECK(f.scheduler.write_pty_description(slave, head));
    usize copies = 0, checks_seen = 0;
    auto failed = f.scheduler.read_pty_prepared(
        master,
        endpoint,
        16,
        false,
        {},
        [&](std::span<const std::byte> bytes) -> Status
        {
            CHECK(!bytes.empty() && bytes[0] == std::byte{'w'});
            // Overtake the commit: new input moves the pair's revision.
            const std::byte late{static_cast<std::byte>('a' + copies++)};
            CHECK(f.scheduler.write_pty_description(slave, {&late, 1}));
            return {};
        },
        [&](usize count)
        {
            CHECK(count == 16);
            ++checks_seen;
            return false;
        }
    );
    CHECK(!failed && failed.status().code() == StatusCode::fault);
    CHECK(copies == Scheduler::pty_read_attempts - 1 && checks_seen == 1);
    std::array<std::byte, 16> out{};
    auto read = f.scheduler.read_pty_description(master, out);
    CHECK(read && read.value() == head.size() + copies);
    for (usize index = 0; index < head.size(); ++index)
    {
        CHECK(out[index] == head[index]);
    }
    for (usize index = 0; index < copies; ++index)
    {
        CHECK(out[head.size() + index] == static_cast<std::byte>('a' + index));
    }
    for (const auto fd : fds)
    {
        CHECK(f.scheduler.close_descriptor(resources, fd));
    }
    expect_clean_checks();
    std::printf("tty_last_attempt_keeps_input overtaken=%zu kept=%zu\n", copies, read.value());
}

// A poll's arm against a wake (spec 4.3 A3, WP7a: a free poll links its
// channels without the kernel lock): one CPU registers its poll wait, links
// it on a pipe's read channel (watch_channel, from its CPU slot) and then
// checks the pipe, completing its own wait when the pipe is ready; another
// writes the pipe and wakes the channel. A waker that came first is seen by
// the check, one that came after the link finds the entry: the wait always
// completes, and no channel entry is left behind.
void poll_watch_versus_wake()
{
    Fixture f;
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    auto created = f.scheduler.create_pipe(resources);
    CHECK(created);
    const auto pipe = f.scheduler.open_description(f.description(pid, created.value()[0]))->pipe;
    const auto& owner = f.thread(pid);
    const FreePaths free_paths;
    constexpr usize rounds = 20000;
    Barrier barrier{2};
    std::atomic<usize> lost{0}, self_completed{0}, woken{0};
    Order order;
    std::thread writer(
        [&]
        {
            const smp::ScopedHostedCpu cpu{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                delay(round, 1);
                order.before(round, 1);
                const std::byte byte{0x37};
                CHECK(f.scheduler.write_pipe_fragment(pipe, {&byte, 1}, true));
                order.after(round, 1);
                barrier.arrive_and_wait();
            }
        }
    );
    {
        const smp::ScopedHostedCpu cpu{0};
        for (usize round = 0; round < rounds; ++round)
        {
            f.run(pid);
            barrier.arrive_and_wait();
            delay(round, 0);
            order.before(round, 0);
            // Insert, then check (A3).
            auto registration = f.scheduler.register_current_wait(ThreadWaitReason::poll, 0);
            CHECK(registration);
            const auto ticket = registration.value();
            CHECK(f.scheduler.watch_channel(ticket, ThreadWaitReason::pipe_read, pipe));
            auto ready = f.scheduler.pipe_readiness(pipe);
            CHECK(ready);
            if (ready.value().buffered && f.scheduler.complete_wait(ticket, WaitCompletion::ready, WakeSource::thread))
            {
                self_completed.fetch_add(1, std::memory_order_relaxed);
            }
            order.after(round, 0);
            f.scheduler.put_prev(0);
            barrier.arrive_and_wait();
            const auto& thread = owner;
            if (thread.wait_registration.pending(ticket))
            {
                lost.fetch_add(1);
            }
            CHECK(
                !thread.wait_registration.pending(ticket)
                && thread.wait_registration.completion() == WaitCompletion::ready
            );
            // The owner resumes: unlinks what is left and takes the byte.
            f.run(pid);
            f.scheduler.settle_wait_links(0);
            std::array<std::byte, 1> out{};
            CHECK(f.scheduler.read_pipe(pipe, out, true));
            f.scheduler.put_prev(0);
        }
    }
    writer.join();
    woken = rounds - self_completed.load();
    CHECK(lost.load() == 0 && self_completed.load() > 0 && woken.load() > 0);
    CHECK(f.scheduler.wait_channels().linked(static_cast<u8>(ThreadWaitReason::pipe_read), pipe) == 0);
    for (const auto fd : created.value())
    {
        CHECK(f.scheduler.close_descriptor(resources, fd));
    }
    expect_clean_checks();
    std::printf(
        "poll_watch_vs_wake rounds=%zu self=%zu woken=%zu lost=0\n",
        rounds,
        self_completed.load(),
        woken.load()
    );
}

void udp_ticket_lifetime()
{
    Fixture f;
    const auto pid = f.process();
    f.run(pid);
    auto& scheduler = f.scheduler;
    const auto ticket = scheduler.register_current_wait(ThreadWaitReason::udp_receive, 1);
    CHECK(ticket);
    scheduler.put_prev(0);
    auto pin = scheduler.pin(pid);
    CHECK(pin);
    auto& slot = *pin.slot();
    {
        // Leave the old PCB intact while modelling a slot being reused.
        const TaskGuard guard{slot};
        slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::embryo));
        CHECK(!scheduler.wait_pending(ticket.value()));
        slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::live));
        slot.pid.store(pid + 1);
        CHECK(!scheduler.wait_pending(ticket.value()));
        slot.pid.store(pid);
    }
    // Exec must wait for a ticket reader before cancelling the leader.
    std::thread exec;
    {
        const TaskGuard guard{slot};
        const auto before = smp::lock_stat_total(smp::LockStat::task, true);
        exec = std::thread(
            [&]
            {
                const smp::ScopedHostedCpu cpu{1};
                CHECK(scheduler.replace_image(pid, f.context, {}));
            }
        );
        while (smp::lock_stat_total(smp::LockStat::task, true) == before)
        {
            std::this_thread::yield();
        }
        CHECK(scheduler.wait_pending(ticket.value()));
    }
    exec.join();
    CHECK(!scheduler.wait_pending(ticket.value()));
    expect_clean_checks();
}

void detached_ticket_lifetime()
{
    Fixture f;
    auto& scheduler = f.scheduler;
    const auto pid = f.process();
    f.run(pid);
    auto pin = scheduler.pin(pid);
    CHECK(pin);
    auto& slot = *pin.slot();
    for (bool embryo : {true, false})
    {
        const auto wait = scheduler.register_current_wait(ThreadWaitReason::pipe_write, 7);
        CHECK(wait && scheduler.arm_wait_deadline(wait.value(), 42, DeadlineAction::probe));
        // Leave a matching registration behind the changed slot header.
        {
            const TaskGuard guard{slot};
            if (embryo)
            {
                slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::embryo));
            }
            else
            {
                slot.pid.store(pid + 1);
            }
        }
        // Neither detached batch may reach a second hold for a claim or probe.
        const auto holds = [] { return smp::lock_stat_total(smp::LockStat::task, false); };
        const auto before = holds();
        scheduler.wake_waiters(ThreadWaitReason::pipe_write, 7);
        CHECK(holds() == before + 1);
        std::array<u16, max_processes> due{};
        CHECK(scheduler.expire_deadlines(42, due) == 0 && holds() == before + 2);
        CHECK(!scheduler.complete_wait(wait.value(), WaitCompletion::ready));
        CHECK(!scheduler.probe_wait(wait.value()));
        CHECK(!scheduler.move_pending_wait(wait.value(), [] { CHECK(false); }));
        CHECK(!scheduler.arm_wait_deadline(wait.value(), 43, DeadlineAction::probe));
        CHECK(!scheduler.wait_snapshot(slot.block(), slot.block().leader()).live());
        {
            const TaskGuard guard{slot};
            slot.pid.store(pid);
            slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::live));
        }
        CHECK(scheduler.wait_pending(wait.value()));
        auto& thread = slot.block().leader();
        {
            const TaskGuard guard{slot};
            thread.slot_state = ThreadSlotState::exited;
        }
        CHECK(!scheduler.wait_pending(wait.value()));
        CHECK(!scheduler.probe_wait(wait.value()));
        CHECK(!scheduler.move_pending_wait(wait.value(), [] { CHECK(false); }));
        CHECK(!scheduler.arm_wait_deadline(wait.value(), 43, DeadlineAction::probe));
        {
            const TaskGuard guard{slot};
            thread.slot_state = ThreadSlotState::live;
        }
        scheduler.cancel_current_wait(wait.value());
    }
    scheduler.put_prev(0);
    expect_clean_checks();
}

// A shared client can see two full listeners between a call and its link.
void connect_channels()
{
    Fixture f;
    const auto pid = f.process();
    f.run(pid);
    auto& scheduler = f.scheduler;
    auto& resources = f.resources(pid);
    const auto socket = [&]
    {
        const auto fd = scheduler.create_unix_socket(resources);
        CHECK(fd);
        return fd.value();
    };
    const UnixPeerCredentials peer{pid, 0, 0};
    const auto listener = [&](std::string_view name)
    {
        const auto id = f.description(pid, socket());
        CHECK(scheduler.bind_unix_abstract(id, name));
        CHECK(scheduler.listen_unix_socket(id, 1, peer));
        CHECK(scheduler.connect_unix_socket(f.description(pid, socket()), nullptr, peer, name));
        return id;
    };
    const std::string_view first{"\0a", 2}, second{"\0b", 2};
    const auto a = listener(first), b = listener(second);
    const auto fd = socket();
    const auto client = f.description(pid, fd);
    for (const bool change : {false, true})
    {
        bool complete = true;
        usize calls{};
        const auto run = [&](u64& key) -> i64
        {
            const auto target = change && calls ? second : first;
            ++calls;
            if (change && calls == 2)
            {
                scheduler.wake_waiters(ThreadWaitReason::pipe_write, SchedulerState::unix_connect_wait_key(a));
            }
            CHECK(scheduler.connect_unix_socket(client, nullptr, peer, target, &key).code() == StatusCode::would_block);
            std::thread other(
                [&]
                {
                    const smp::ScopedHostedCpu cpu{1};
                    u64 unrelated{};
                    CHECK(
                        scheduler.connect_unix_socket(client, nullptr, peer, second, &unrelated).code()
                        == StatusCode::would_block
                    );
                    CHECK(unrelated == SchedulerState::unix_connect_wait_key(b));
                }
            );
            other.join();
            return -11;
        };
        CHECK(
            user::native::run_unix_path_call(
                scheduler,
                *scheduler.find(pid),
                abi::linux_user::UnixPathCall::connect,
                fd,
                false,
                complete,
                run
            )
            == -11
        );
        const auto wait = scheduler.wait_snapshot(*scheduler.find(pid), f.thread(pid));
        CHECK(calls == (change ? 3u : 2u));
        CHECK(!complete && wait.active && wait.key == SchedulerState::unix_connect_wait_key(change ? b : a));
        CHECK(scheduler.listen_unix_socket(a, 1, peer));
        CHECK(scheduler.wait_pending(wait.ticket));
        CHECK(scheduler.listen_unix_socket(a, change ? 3 : 2, peer));
        if (change)
        {
            // B is still full, but a peer connected the shared client to A.
            CHECK(scheduler.wait_pending(wait.ticket));
            CHECK(scheduler.connect_unix_socket(client, nullptr, peer, first));
            CHECK(!scheduler.wait_pending(wait.ticket));
            CHECK(scheduler.connect_unix_socket(client, nullptr, peer, second).code() == StatusCode::busy);
        }
        else
        {
            CHECK(!scheduler.wait_pending(wait.ticket));
            CHECK(scheduler.connect_unix_socket(f.description(pid, socket()), nullptr, peer, first));
        }
        CHECK(scheduler.resume_current(0));
    }
    scheduler.put_prev(0);
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void description_pages()
{
    Fixture f;
    auto& scheduler = f.scheduler;
    alignas(4096) static std::array<std::byte, 8192> backing{};
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<8> metadata;
    static FilePages pool;
    memory::MemoryRegion region{reinterpret_cast<uptr>(backing.data()), backing.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    CHECK(pool.activate(frames, FilePages::Source::linker_reserved, 1));
    scheduler.bind_pipe_pages(pool);
    constexpr u16 first = 8, end = first + 4;
    for (u16 id = 3; id < end; ++id)
    {
        auto made = scheduler.allocate_description({});
        CHECK(made && made.value() == id);
        CHECK(pool.object_count() == (id < first ? 0u : 1u));
    }
    CHECK(pool.object_count() == 1);
    // No frame is left: the kernel's own caller gets a system entry.
    CHECK(scheduler.allocate_description({}).value() == 4032 && pool.object_count() == 1);
    scheduler.discard_description(4032);
    auto* held = scheduler.open_description(first);
    auto* lock = scheduler.position_lock(held);
    CHECK(lock && scheduler.retain_description(first));
    for (u16 id = first + 1; id < end; ++id)
    {
        scheduler.discard_description(id);
    }
    CHECK(scheduler.position_lock(held) == lock && pool.object_count() == 1);
    CHECK(scheduler.release_description(first));
    CHECK(!scheduler.open_description(first) && !pool.object_count());
    auto next = scheduler.allocate_description({});
    CHECK(next && next.value() == first && !scheduler.open_description(first)->references);
    for (u16 id = 3; id <= first; ++id)
    {
        scheduler.discard_description(id);
    }
    CHECK(!pool.object_count() && scheduler.open_tables_usage().descriptions.used == 3);
    // An ordinary caller has the last frame: the system entries need none.
    DescriptionStore store;
    for (u16 id = 3; id < end; ++id)
    {
        CHECK(store.claim(&pool, false, {}).value() == id);
    }
    CHECK(store.claim(&pool, false, {}).status().code() == StatusCode::no_memory);
    for (u16 id = 4032; id < 4096; ++id)
    {
        const auto made = store.claim(&pool, true, {});
        CHECK(made && made.value() == id);
    }
    CHECK(store.claim(&pool, true, {}).status().code() == StatusCode::no_memory);
    store.retire(4050);
    CHECK(store.claim(&pool, true, {}).value() == 4050);
    // A frame comes back: ordinary entries serve everybody again.
    for (u16 id = first; id < end; ++id)
    {
        store.retire(id);
    }
    CHECK(!pool.object_count() && store.claim(&pool, true, {}).value() == first);
}

void description_capacity()
{
    const smp::ScopedHostedCpu cpu{0};
    auto vfs = std::make_unique<fs::VirtualFileSystem>();
    CHECK(vfs->create("/held", fs::NodeType::regular));
    auto* node = vfs->lookup("/held");
    CHECK(node);
    Fixture f;
    auto& s = f.scheduler;
    for (usize i = 0; i < 10; ++i)
    {
        auto& resources = f.resources(f.process());
        for (i32 fd = 3; fd < 64; ++fd)
        {
            auto id = s.allocate_description({.readable = true, .node = node});
            CHECK(id && s.install_descriptor(resources, fd, id.value()));
        }
    }
    CHECK(s.open_description_count() == 613);
    CHECK(s.drain_all_resources());
    CHECK(!s.open_description_count());
    DescriptionStore slots;
    for (usize i = 3; i < 4096; ++i)
    {
        if (i == 4032)
        {
            CHECK(slots.claim(nullptr, false, {}).status().code() == StatusCode::system_file_limit);
        }
        CHECK(slots.claim(nullptr, i >= 4032, {}));
    }
    CHECK(!slots.claim(nullptr, true, {}));
    slots.retire(4095);
    CHECK(!slots.claim(nullptr, false, {}));
    CHECK(slots.claim(nullptr, true, {}).value() == 4095);
    slots.retire(4000);
    CHECK(slots.claim(nullptr, false, {}).value() == 4000);
}

// A release walks the open descriptions for stranded rights only when it can
// strand some.
void rights_collection_cost()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    auto& resources = f.resources(f.process());
    for (usize i = 0; i < 400; ++i)
    {
        CHECK(s.allocate_description({}));
    }
    auto pair = s.create_unix_socketpair(resources, false, 0, {1, 0, 0});
    CHECK(pair);
    const auto sender = pair.value()[0], receiver = pair.value()[1];
    const std::byte payload{1};
    const std::array<i32, 1> rights{receiver};
    CHECK(s.send_unix_rights(resources, sender, {&payload, 1}, rights, true, {1, 0, 0}));
    lookup_counts = {};
    for (usize i = 0; i < 16; ++i)
    {
        auto pin = s.pin_descriptor(resources, receiver, true);
        CHECK(pin && pin.referenced() && pin.reset());
    }
    CHECK(lookup_counts.descriptions < 16 * 16);
    // The queue of the closed receiver holds the receiver: the pin was its
    // last reference from outside, so dropping it collects the pair's cycle.
    const auto count = s.open_description_count();
    auto pin = s.pin_descriptor(resources, receiver, true);
    CHECK(pin && s.close_descriptor(resources, receiver));
    CHECK(s.open_description_count() == count);
    CHECK(!pin.release_unless_last() && pin.reset());
    CHECK(s.open_description_count() == count - 1);
}

void descriptor_leaves()
{
    static_assert(sizeof(FileDescriptorTable) < 1024);
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    const auto pid = f.process();
    auto& r = f.resources(pid);
    constexpr i32 last = max_process_fds - 1;
    alignas(4096) static std::array<std::byte, 8192> backing{};
    static memory::FrameAllocator frames;
    static memory::FrameMetadataStorage<8> metadata;
    static FilePages pool;
    memory::MemoryRegion region{reinterpret_cast<uptr>(backing.data()), backing.size(), memory::RegionType::usable};
    CHECK(frames.initialize({&region, 1}, 4096, metadata.bytes));
    CHECK(pool.activate(frames, FilePages::Source::linker_reserved, 1));
    s.bind_pipe_pages(pool);
    CHECK(!r.files.entry(last));
    // A leaf containing only a process-local alias must cost the child no frame.
    const auto events = s.create_child_events(pid);
    CHECK(events);
    const auto id = f.description(r, events.value());
    CHECK(s.install_descriptor(r, last, id, false));
    CHECK(r.files.set_close_on_exec(events.value(), false));
    CHECK(!r.files.entry(last)->close_on_exec && !r.files.entry(events.value())->close_on_exec);
    const auto staged = s.fork_process(pid, false);
    CHECK(staged && !s.find(staged.value()) && s.find(pid)->children().empty());
    auto* embryo = s.staged_fork(pid, staged.value());
    CHECK(embryo && !embryo->fd_table().entry(last) && !embryo->fd_table().contains(events.value()));
    CHECK(s.open_description(id)->references == 2 && pool.object_count() == 1);
    CHECK(s.discard_fork(pid, staged.value()));
    CHECK(s.close_on_exec_descriptors(r) && !s.open_description(id) && r.files.open_count() == 3);
    CHECK(s.install_descriptor(r, last, 1, true));
    auto* open = s.open_description(1);
    const auto refs = open->references;
    CHECK(s.fork_process(pid).status().code() == StatusCode::no_memory);
    CHECK(open->references == refs && pool.object_count() == 1);
    CHECK(r.limits.update(r.limits.open_files, {3, max_process_fds}, false) == 0);
    CHECK(!s.reserve_descriptor_slot(r));
    for (bool shared : {false, true})
    {
        for (i32 fd : {1, last})
        {
            LookupCounts total{};
            for (usize i = 0; i < 10000; ++i)
            {
                lookup_counts = {};
                auto pin = s.pin_descriptor(r, fd, shared);
                CHECK(pin.get() == open);
                total.slots += lookup_counts.slots;
                total.leaves += lookup_counts.leaves;
                total.descriptions += lookup_counts.descriptions;
            }
            CHECK(total.slots == 10000 && total.leaves == (fd == last ? 10000u : 0u) && !total.descriptions);
            std::printf(
                "pins=10000 shared=%d fd=%d slots=%zu leaves=%zu ofd_probes=%zu\n",
                shared,
                fd,
                total.slots,
                total.leaves,
                total.descriptions
            );
        }
    }
    CHECK(s.close_on_exec_descriptors(r));
    CHECK(!r.files.contains(last) && pool.object_count() == 1);
    CHECK(s.drain_all_resources() && !pool.object_count());

    // Only the embryo draws from this pool. A failed snapshot must return its leaf immediately.
    Fixture retry;
    auto& scheduler = retry.scheduler;
    const auto parent = retry.process();
    CHECK(scheduler.install_descriptor(retry.resources(parent), last, 1));
    scheduler.bind_pipe_pages(pool);
    auto* shared = scheduler.open_description(1);
    const auto saved = shared->references;
    shared->references = ~usize{0} - 1;
    CHECK(scheduler.fork_process(parent).status().code() == StatusCode::overflow);
    CHECK(shared->references == ~usize{0} - 1 && !pool.object_count());
    shared->references = saved;
    const auto child = scheduler.fork_process(parent, false);
    CHECK(child && pool.object_count() == 1 && shared->references == saved + 2);
    CHECK(scheduler.discard_fork(parent, child.value()) && !pool.object_count() && shared->references == saved);
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void shared_udp_description()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& scheduler = f.scheduler;
    const auto pid = f.process();
    auto& process = *scheduler.find(pid);
    auto udp = std::make_unique<net::NativeUdpService>();
    CHECK(udp->configure({{2, 0, 0, 0, 0, 1}, {2, 0, 0, 0, 0, 2}, {10, 0, 0, 1}, {10, 0, 0, 2}}));
    CHECK(scheduler.set_native_udp_service(*udp));
    auto opened = udp->open();
    CHECK(opened);
    auto id = scheduler.allocate_description({.readable = true, .writable = true, .native_udp_handle = opened.value()});
    CHECK(id && scheduler.install_descriptor(process.resources(), 3, id.value()));
    Status failure{};
    user::native::linux_udp::OriginalUdpDescription original{scheduler, failure};
    const auto& files = smp::lock_stat_cpus[0].acquired[static_cast<usize>(smp::LockStat::files)];
    auto before = files.load();
    CHECK(original.acquire(process, 3) && original.held());
    CHECK(files.load() > before);
    CHECK(scheduler.close_descriptor(process.resources(), 3));
    CHECK(udp->binding(opened.value()) && original.release() && failure);
    CHECK(!udp->active_sockets() && scheduler.drain_all_resources());
    expect_clean_checks();
}

void shared_tcp_description()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto pid = f.process();
    auto& scheduler = f.scheduler;
    auto& process = *scheduler.find(pid);
    auto tcp = std::make_unique<net::NativeTcpStreamService>(net::tcp::TableIdentity{901});
    CHECK(scheduler.set_native_tcp_service(*tcp));
    net::TcpStreamOperations operations{scheduler, *tcp};
    auto fd = operations.open(pid);
    CHECK(fd);
    CHECK(operations.bind(pid, fd.value(), {{192, 0, 2, 1}, 8080}));
    CHECK(operations.listen(pid, fd.value(), 1));
    const auto id = f.description(pid, fd.value());
    auto child = scheduler.fork_process(pid);
    CHECK(child);
    auto& inherited = f.resources(child.value());
    auto& own = process.resources();
    Status failure{};
    constexpr usize rounds = 256;
    Barrier barrier{2};
    std::thread sibling(
        [&]
        {
            const smp::ScopedHostedCpu second{1};
            for (usize n = 0; n < rounds; ++n)
            {
                barrier.arrive_and_wait();
                CHECK(scheduler.install_descriptor(own, 9, id));
                CHECK(scheduler.close_descriptor(own, 9));
                CHECK(scheduler.install_descriptor(inherited, 9, id));
                CHECK(scheduler.close_descriptor(inherited, 9));
            }
        }
    );
    for (usize n = 0; n < rounds; ++n)
    {
        barrier.arrive_and_wait();
        const auto& files = smp::lock_stat_cpus[0].acquired[static_cast<usize>(smp::LockStat::files)];
        {
            const AddressSpaceGate::Hold hold(own.mm);
            const auto start = files.load();
            CHECK(user::native::canonical_tcp_fd(scheduler, process, fd.value()));
            CHECK(files.load() > start);
            const auto again = files.load();
            CHECK(!user::native::unix_path_fd(scheduler, process, 9));
            CHECK(files.load() > again);
            static_cast<void>(user::native::canonical_tcp_fd(scheduler, process, 9));
        }
        const net::ServiceScope gate;
        user::native::TcpOriginalDescription original{scheduler, *tcp, failure};
        const auto before = files.load();
        CHECK(original.acquire(process, fd.value()).value() == user::native::TcpDescriptionKind::retained_tcp);
        CHECK(files.load() > before);
        auto accept = operations.begin_accept(pid, fd.value());
        CHECK(accept && accept.value().live() && original.live());
    }
    sibling.join();
    CHECK(failure && scheduler.open_description(id)->references == 2);
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void descriptor_snapshot()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    const auto pid = f.process();
    auto& r = f.resources(pid);
    constexpr i32 last = max_process_fds - 1;
    auto a = s.reserve_descriptor_slot(r, 31);
    auto b = s.reserve_descriptor_slot(r, 31);
    CHECK(a && b && a.value().fd == 31 && b.value().fd == 32);
    CHECK(s.install_descriptor(r, last, 1, true));
    auto* open = s.open_description(1);
    const auto refs = open->references;
    const auto first = s.open_description(0)->references;
    open->references = ~usize{0} - 1;
    CHECK(s.fork_process(pid).status().code() == StatusCode::overflow);
    CHECK(open->references == ~usize{0} - 1 && s.open_description(0)->references == first);
    open->references = refs;
    auto child = s.fork_process(pid);
    CHECK(child);
    auto& copy = f.resources(child.value());
    CHECK(!copy.files.has_reservations() && copy.files.lowest_free(31, last) == 31);
    CHECK(copy.files.entry(last)->open == open && open->references == refs + 2);
    CHECK(s.close_descriptor_range(copy, 3, last - 1) && copy.files.contains(last));
    CHECK(s.close_on_exec_descriptors(copy) && !copy.files.contains(last));
    CHECK(r.files.contains(last));
    s.cancel_descriptor_slot(r, a.value());
    s.cancel_descriptor_slot(r, b.value());
    for (i32 fd = 3; fd < last; ++fd)
    {
        CHECK(r.files.lowest_free(0, max_process_fds) == fd);
        CHECK(s.install_descriptor(r, fd, 1));
    }
    CHECK(r.files.lowest_free(0, max_process_fds) == -1);
    lookup_counts = {};
    auto dense = s.fork_process(pid);
    const auto probes = lookup_counts;
    // Include the private leaf rechecks.
    CHECK(probes.slots <= 4 * max_process_fds + 32);
    CHECK(probes.descriptions <= max_process_fds + 32);
    std::printf("fork_fds=%zu slots=%zu ofd_probes=%zu\n", max_process_fds, probes.slots, probes.descriptions);
    CHECK(dense && f.resources(dense.value()).files.open_count() == max_process_fds);
    CHECK(s.close_descriptor_range(r, 31, last));
    CHECK(r.files.open_count() == 31 && r.files.lowest_free(0, max_process_fds) == 31);
    CHECK(s.drain_all_resources() && !s.open_description_count());
    expect_clean_checks();
}

void poll_link_capacity()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto pid = f.process();
    f.run(pid);
    auto& scheduler = f.scheduler;
    auto armed = scheduler.register_current_wait(ThreadWaitReason::poll, 0);
    CHECK(armed);
    for (usize i = 0; i < max_wait_links; ++i)
    {
        CHECK(scheduler.watch_channel(armed.value(), ThreadWaitReason::pipe_read, i));
    }
    CHECK(scheduler.wait_channels().claimed() == max_wait_links);
    CHECK(scheduler.complete_wait(armed.value(), WaitCompletion::cancelled));
    scheduler.release_wait_links(*scheduler.find(pid), f.thread(pid));
    CHECK(!scheduler.wait_channels().claimed());
    expect_clean_checks();
}

void retained_provider_counts()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& scheduler = f.scheduler;
    auto vfs = std::make_unique<fs::VirtualFileSystem>();
    driver::ConsoleDriver console;
    posix::PosixService service;
    CHECK(service.initialize(*vfs, console, scheduler));
    const auto pid = f.process();
    auto& resources = f.resources(pid);
    auto pipe = scheduler.create_pipe(resources);
    auto pair = scheduler.prepare_pty_pair(pid, 0);
    CHECK(pipe && pair && pair.value().validate());
    pair.value().publish_checked();
    const auto reader = f.description(pid, pipe.value()[0]);
    const auto master = f.description(pid, pair.value().descriptors()[0]);
    auto instance = scheduler.create_desktop_object(DesktopKind::epoll);
    CHECK(instance);
    auto ep = scheduler.allocate_description({.desktop = instance.value()});
    CHECK(ep && scheduler.install_descriptor(resources, 12, ep.value()));
    CHECK(scheduler.epoll_control(ep.value(), 1, reader, pipe.value()[0], 1, 1));
    CHECK(scheduler.epoll_control(ep.value(), 1, master, pair.value().descriptors()[0], 1, 2));
    const auto probe = [&](usize expected)
    {
        EpollSnapshot entries;
        EpollCursor cursor{.delivery = true};
        CHECK(scheduler.epoll_registrations(ep.value(), entries, &cursor).value() == expected);
        if (expected)
        {
            CHECK(entries[0].description == master && !entries.ticket(0).scan);
            scheduler.epoll_finish(ep.value(), entries.ticket(0), entries[0].edge, false, false, 0);
        }
    };
    probe(1);
    probe(0);
    const auto key = scheduler.pty_wait_key(scheduler.open_description(master)->pty_endpoint);
    scheduler.wake_waiters(ThreadWaitReason::pty_write, key);
    probe(0);
    scheduler.wake_waiters(ThreadWaitReason::pty_read, key);
    probe(1);
    auto child = scheduler.fork_process(pid);
    CHECK(child);
    auto& inherited = f.resources(child.value());
    const auto& table = smp::lock_stat_cpus[0].acquired[static_cast<usize>(smp::LockStat::ofd_table)];
    constexpr usize rounds = 256;
    Barrier barrier{2};
    {
        const FreePaths free_paths;
        std::thread sibling(
            [&]
            {
                const smp::ScopedHostedCpu second{1};
                for (usize i = 0; i < rounds; ++i)
                {
                    barrier.arrive_and_wait();
                    EpollSnapshot snapshot{};
                    CHECK(scheduler.epoll_registrations(ep.value(), snapshot).value() == 2);
                    CHECK(scheduler.pin_descriptor(inherited, pipe.value()[0], true));
                }
            }
        );
        for (usize i = 0; i < rounds; ++i)
        {
            EpollSnapshot snapshot{};
            CHECK(scheduler.epoll_registrations(ep.value(), snapshot).value() == 2);
            barrier.arrive_and_wait();
            auto count = table.load();
            CHECK(service.ready_description(reader, posix::ReadyEvents::readable));
            CHECK(table.load() > count);
            count = table.load();
            CHECK(scheduler.pty_description_readiness(master));
            CHECK(table.load() > count);
            count = table.load();
            CHECK(scheduler.pty_write_progress(master, std::byte{'x'}));
            CHECK(table.load() > count);
        }
        sibling.join();
    }
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void announced_description_races()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto pid = f.process();
    auto& scheduler = f.scheduler;
    auto& files = f.resources(pid);
    auto instance = scheduler.create_desktop_object(DesktopKind::epoll);
    CHECK(instance);
    auto ep = scheduler.allocate_description({.desktop = instance.value()});
    CHECK(ep && scheduler.install_descriptor(files, 12, ep.value()));
    auto pair = scheduler.create_pipe(files);
    CHECK(pair);
    const i32 fd = pair.value()[0];
    const auto reader = f.description(pid, fd);
    const auto pipe = scheduler.open_description(reader)->pipe;
    constexpr u32 edge = 0x80000001, once = 0x40000001;
    const auto list = [&](EpollSnapshot& entries)
    {
        EpollCursor cursor{.delivery = true};
        auto count = scheduler.epoll_registrations(ep.value(), entries, &cursor);
        CHECK(count && !cursor.more);
        return count.value();
    };
    const auto finish = [&](EpollSnapshot& entries)
    { scheduler.epoll_finish(ep.value(), entries.ticket(0), entries[0].edge, true, false, 0); };
    constexpr usize rounds = 128;
    Barrier barrier{2};
    {
        const FreePaths free_paths;
        std::thread sibling(
            [&]
            {
                const smp::ScopedHostedCpu second{1};
                const std::byte byte{42};
                for (usize i = 0; i < rounds; ++i)
                {
                    barrier.arrive_and_wait();
                    CHECK(scheduler.write_pipe(pipe, {&byte, 1}, true));
                    barrier.arrive_and_wait();
                    barrier.arrive_and_wait();
                    CHECK(scheduler.write_pipe(pipe, {&byte, 1}, true));
                    barrier.arrive_and_wait();
                }
                barrier.arrive_and_wait();
                static_cast<void>(scheduler.write_pipe(pipe, {&byte, 1}, true));
            }
        );
        for (usize i = 0; i < rounds; ++i)
        {
            barrier.arrive_and_wait();
            CHECK(scheduler.epoll_control(ep.value(), 1, reader, fd, edge, i));
            barrier.arrive_and_wait();
            EpollSnapshot first{};
            CHECK(list(first) == 1 && first[0].data == i);
            CHECK(scheduler.poll_source(reader, first.ticket(0)));
            barrier.arrive_and_wait();
            if (i % 3 == 0)
            {
                finish(first);
            }
            else
            {
                if (i % 3 == 1)
                {
                    CHECK(scheduler.epoll_control(ep.value(), 2, reader, fd, 0, 0));
                }
                CHECK(scheduler.epoll_control(ep.value(), i % 3 == 1 ? 1 : 3, reader, fd, once, i + 1));
                // A delayed commit may not disable a modified or reused slot.
                CHECK(!scheduler.poll_source(reader, first.ticket(0)));
                finish(first);
            }
            barrier.arrive_and_wait();
            EpollSnapshot second{}, quiet{};
            CHECK(list(second) == 1 && second[0].data == i + (i % 3 != 0));
            finish(second);
            CHECK(list(quiet) == 0);
            CHECK(scheduler.epoll_control(ep.value(), 2, reader, fd, 0, 0));
            std::array<std::byte, 2> bytes{};
            CHECK(scheduler.read_pipe(pipe, bytes, true).value() == bytes.size());
        }
        CHECK(scheduler.epoll_control(ep.value(), 1, reader, fd, edge, 42));
        barrier.arrive_and_wait();
        CHECK(scheduler.close_descriptor(files, fd));
        auto reused = scheduler.allocate_description({.readable = true});
        CHECK(reused && reused.value() == reader && scheduler.install_descriptor(files, fd, reused.value()));
        sibling.join();
        EpollSnapshot empty{};
        CHECK(list(empty) == 0);
    }
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void close_across_delivery()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto pid = f.process();
    auto& scheduler = f.scheduler;
    auto& files = f.resources(pid);
    const auto install = [&](DesktopKind kind, i32 fd)
    {
        auto object = scheduler.create_desktop_object(kind, 1);
        CHECK(object);
        auto id = scheduler.allocate_description({.desktop = object.value()});
        CHECK(id && scheduler.install_descriptor(files, fd, id.value()));
        return id.value();
    };
    const auto set = install(DesktopKind::epoll, 3);
    const auto target = install(DesktopKind::eventfd, 4);
    CHECK(scheduler.epoll_control(set, 1, target, 4, 0x40000001, 1));
    {
        const FreePaths free_paths;
        EpollSnapshot old{};
        EpollCursor cursor{.delivery = true};
        CHECK(scheduler.epoll_registrations(set, old, &cursor).value() == 1);
        const auto ticket = old.ticket(0);
        CHECK(scheduler.poll_source(target, ticket));
        Barrier start{2};
        std::thread sibling(
            [&]
            {
                const smp::ScopedHostedCpu second{1};
                start.arrive_and_wait();
                CHECK(scheduler.close_descriptor(files, 4));
                CHECK(!scheduler.epoll_current(ticket));
                CHECK(install(DesktopKind::eventfd, 4) == target);
                // A nested instance can also retire. Its first watch reuses order and index.
                CHECK(scheduler.close_descriptor(files, 3));
                CHECK(install(DesktopKind::epoll, 3) == set);
                CHECK(scheduler.epoll_control(set, 1, target, 4, 0x40000001, 2));
            }
        );
        start.arrive_and_wait();
        static_cast<void>(scheduler.poll_source(target, ticket));
        sibling.join();
        CHECK(!scheduler.poll_source(target, ticket));
        scheduler.epoll_finish(set, ticket, old[0].edge, true, false, 0);
        EpollSnapshot replacement{};
        EpollCursor fresh{.delivery = true};
        CHECK(scheduler.epoll_registrations(set, replacement, &fresh).value() == 1);
        CHECK(replacement[0].data == 2 && replacement.ticket(0).generation != ticket.generation);
        CHECK(replacement.ticket(0).index == ticket.index && replacement.ticket(0).order == ticket.order);
    }
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void timer_alias_cost()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& scheduler = f.scheduler;
    auto& files = f.resources(f.process());
    i32 fd = 3;
    const auto install = [&](DesktopKind kind)
    {
        auto handle = scheduler.create_desktop_object(kind);
        CHECK(handle);
        auto id = scheduler.allocate_description({.desktop = handle.value()});
        CHECK(id && scheduler.install_descriptor(files, fd++, id.value()));
        return id.value();
    };
    const auto a = install(DesktopKind::timerfd), b = install(DesktopKind::timerfd);
    std::array<u16, 15> sets{};
    for (auto& set : sets)
    {
        set = install(DesktopKind::epoll);
    }
    constexpr u32 edge = 0x80000001;
    usize registered{};
    for (usize aliases : {1, 500})
    {
        for (auto set : sets)
        {
            for (usize i = registered; i < aliases; ++i)
            {
                CHECK(scheduler.epoll_control(set, 1, a, i, edge, i));
                CHECK(scheduler.epoll_control(set, 1, b, i + 500, edge, i + 500));
            }
        }
        registered = aliases;
        CHECK(scheduler.timerfd_settime(a, 0, 10, 0));
        epoll_node_visits = epoll_deadline_steps = 0;
        CHECK(scheduler.timerfd_settime(b, 0, 20, 20));
        const auto steps = sets.size() * 6;
        CHECK(epoll_deadline_steps == steps && !epoll_node_visits);
        CHECK(scheduler.epoll_timer(sets.front(), 0, false).description == a);
        CHECK(scheduler.timerfd_readiness(b, 20).value().readable);
        CHECK(epoll_deadline_steps == steps * 2 && epoll_node_visits <= sets.size() * 2);
        std::printf(
            "timer registrations=%zu sets=%zu deadline_steps=%zu alias_visits=%zu\n",
            aliases,
            sets.size(),
            epoll_deadline_steps,
            epoll_node_visits
        );
        for (auto set : sets)
        {
            EpollCursor cursor{.delivery = true};
            usize emitted{};
            do
            {
                EpollSnapshot entries;
                auto count = scheduler.epoll_registrations(set, entries, &cursor);
                CHECK(count && count.value() <= 8);
                for (usize i = 0; i < count.value(); ++i)
                {
                    CHECK(entries[i].description == b && !entries.ticket(i).scan);
                    scheduler.epoll_finish(set, entries.ticket(i), entries[i].edge, true, false, 0);
                    ++emitted;
                }
            } while (cursor.more);
            CHECK(emitted == aliases);
        }
    }
    const auto set = sets.front();
    CHECK(scheduler.timerfd_readiness(b, 40).value().readable);
    // Drop the head and a still unnumbered alias, then cross a batch and rearm.
    CHECK(scheduler.epoll_control(set, 2, b, 500, 0, 0));
    CHECK(scheduler.epoll_control(set, 2, b, 750, 0, 0));
    CHECK(scheduler.epoll_control(set, 3, b, 501, 0x40000001, 501));
    EpollCursor cursor{.delivery = true};
    std::array<bool, 500> delivered{};
    do
    {
        EpollSnapshot entries;
        auto count = scheduler.epoll_registrations(set, entries, &cursor);
        CHECK(count);
        for (usize i = 0; i < count.value(); ++i)
        {
            const usize index = entries[i].data - 500;
            CHECK(index < delivered.size() && !delivered[index]);
            delivered[index] = true;
            scheduler.epoll_finish(set, entries.ticket(i), entries[i].edge, true, false, 0);
        }
    } while (cursor.more);
    for (usize i = 0; i < delivered.size(); ++i)
    {
        CHECK(delivered[i] == (i != 0 && i != 250));
    }
    CHECK(scheduler.timerfd_settime(b, 40, 70, 0, true));
    CHECK(scheduler.epoll_timer(set, 0, true).description == b);
    CHECK(scheduler.timerfd_settime(a, 0, 0, 0));
    CHECK(!scheduler.epoll_timer(set, 0, false).handle);
    CHECK(scheduler.drain_all_resources());
}

void caller_dependent_watches()
{
    struct SeatNode final : fs::Node
    {
        fs::DisplayNodeKind kind{};

        fs::DisplayNode display_node() const override
        {
            return {kind, 0};
        }

        std::string_view name() const override
        {
            return "seat";
        }

        fs::Metadata metadata() const override
        {
            return {.type = fs::NodeType::device};
        }

        Result<fs::FileBuffer> read(usize, usize) const override
        {
            return Status::unsupported();
        }

        Status write(usize, std::span<const std::byte>) override
        {
            return Status::unsupported();
        }

        fs::Node* lookup(std::string_view) override
        {
            return nullptr;
        }

        Status create(std::string_view, fs::NodeType) override
        {
            return Status::unsupported();
        }

        Status chmod(u32) override
        {
            return Status::unsupported();
        }

        Status chown(u32, u32) override
        {
            return Status::unsupported();
        }
    } display, input;

    display.kind = fs::DisplayNodeKind::display;
    input.kind = fs::DisplayNodeKind::input;
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    auto& s = f.scheduler;
    auto& parent = f.resources(f.process());
    auto& child = f.resources(f.process());
    auto instance = s.create_desktop_object(DesktopKind::epoll);
    CHECK(instance);
    auto ep = s.allocate_description({.desktop = instance.value()});
    CHECK(ep && s.install_descriptor(parent, 3, ep.value()) && s.install_descriptor(child, 3, ep.value()));
    for (auto* node : std::array<fs::Node*, 3>{nullptr, &display, &input})
    {
        auto target = s.allocate_description({.readable = true, .input_console = !node, .node = node});
        CHECK(target && s.install_descriptor(parent, 4, target.value()));
        CHECK(s.epoll_control(ep.value(), 1, target.value(), 4, 1, 1));
        for (auto* caller : {&child, &parent})
        {
            const auto id = f.description(*caller, 3);
            EpollCursor cursor{.delivery = true};
            EpollSnapshot entries;
            CHECK(s.epoll_registrations(id, entries, &cursor).value() == 1);
            // A negative sample by the first process must leave the next probe eligible.
            s.epoll_finish(id, entries.ticket(0), entries[0].edge, caller == &parent, false, 0);
        }
        CHECK(s.close_descriptor(parent, 4));
    }
    CHECK(s.drain_all_resources());
}

void watched_description_reuse()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto pid = f.process();
    auto& scheduler = f.scheduler;
    auto& files = f.resources(pid);
    auto instance = scheduler.create_desktop_object(DesktopKind::epoll);
    CHECK(instance);
    auto ep = scheduler.allocate_description({.desktop = instance.value()});
    CHECK(ep && scheduler.install_descriptor(files, 3, ep.value()));
    auto target = scheduler.allocate_description({.readable = true});
    CHECK(target && scheduler.install_descriptor(files, 4, target.value()));
    CHECK(scheduler.epoll_control(ep.value(), 1, target.value(), 4, 1, 42));
    CHECK(scheduler.epoll_control(ep.value(), 1, target.value(), 5, 1, 43));
    // A second registration can exhaust the count partway through a snapshot.
    auto* watched = scheduler.open_description(target.value());
    watched->references = ~usize{0} - 1;
    {
        EpollSnapshot failed{};
        CHECK(!scheduler.epoll_registrations(ep.value(), failed));
    }
    CHECK(watched->references == ~usize{0} - 1 && scheduler.open_description(ep.value())->references == 1);
    watched->references = 1;
    CHECK(scheduler.epoll_control(ep.value(), 2, target.value(), 5, 0, 0));
    {
        EpollSnapshot entries{};
        CHECK(scheduler.epoll_registrations(ep.value(), entries).value() == 1);
        CHECK(scheduler.close_descriptor(files, 4));
        auto pending = scheduler.prepare_descriptor(pid);
        CHECK(pending && pending.value().description() != target.value());
        CHECK(entries[0].description == target.value() && scheduler.open_description(target.value())->readable);
        CHECK(!scheduler.retain_description(pending.value().description()));
        CHECK(pending.value().validate() && pending.value().cancel());
    }
    CHECK(!scheduler.open_description(target.value()));
    auto reuse = scheduler.prepare_descriptor(pid);
    CHECK(reuse && reuse.value().description() == target.value() && reuse.value().cancel());
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

void descriptor_reservation_versus_pty()
{
    const smp::ScopedHostedCpu cpu{0};
    Fixture f;
    const auto accepting = f.process(), terminal = f.process();
    auto& scheduler = f.scheduler;
    constexpr usize rounds = 256;
    Barrier barrier{2};
    std::thread publisher(
        [&]
        {
            const smp::ScopedHostedCpu second{1};
            for (usize round = 0; round < rounds; ++round)
            {
                barrier.arrive_and_wait();
                auto pair = scheduler.prepare_pty_pair(terminal, 0);
                CHECK(pair && pair.value().validate());
                const auto fds = pair.value().descriptors();
                pair.value().publish_checked();
                for (const auto fd : fds)
                {
                    CHECK(scheduler.close_descriptor(f.resources(terminal), fd));
                }
            }
        }
    );
    const auto& table = smp::lock_stat_cpus[0].acquired[static_cast<usize>(smp::LockStat::ofd_table)];
    for (usize round = 0; round < rounds; ++round)
    {
        barrier.arrive_and_wait();
        auto slot = scheduler.prepare_descriptor(accepting);
        CHECK(slot);
        const auto before = table.load();
        CHECK(slot.value().validate());
        CHECK(table.load() > before);
        CHECK(slot.value().cancel());
    }
    publisher.join();
    CHECK(scheduler.close_shutdown_admission());
    CHECK(scheduler.drain_all_resources());
    expect_clean_checks();
}

int main()
{
    descriptor_leaves();
    descriptor_snapshot();
    poll_link_capacity();
    description_capacity();
    description_pages();
    rights_collection_cost();
    retained_provider_counts();
    announced_description_races();
    close_across_delivery();
    timer_alias_cost();
    caller_dependent_watches();
    watched_description_reuse();
    descriptor_reservation_versus_pty();
    shared_udp_description();
    shared_tcp_description();
    detached_ticket_lifetime();
    connect_channels();
    udp_ticket_lifetime();
    shared_observers();
    console_observation();
    closing_channels(false);
    closing_channels(true);
    collect_last_root();
    close_versus_pinned_read();
    close_versus_pin_drop();
    two_thread_openat();
    pipe_no_lost_wake();
    wake_versus_observation();
    probe_versus_park();
    unix_gc_versus_send();
    tty_commit_retry();
    ram_rename_versus_lookup();
    append_versus_append();
    tty_last_attempt_keeps_input();
    poll_watch_versus_wake();
    std::printf(
        "OK_DESCRIPTOR_RACES scope=model checks=%zu model_cpus=%zu guest=0 hardware_smp=0\n",
        checks.load(),
        cpus
    );
}
