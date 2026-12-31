// Exec and exit_group with a sibling thread that another CPU runs, through
// the actual runtime dispatcher, loader, entry stack pool and scheduler
// (spec 4.8). The other CPU is a host thread: it holds the sibling in user
// mode (its scheduler slot and active lease, as the step leaves them), and
// once the group is frozen it returns the way the step does: the post-user
// relock takes the kernel lock that the quiescing caller released, the
// lease is deactivated, the frozen check skips dispatch and put_prev takes
// the thread off its CPU. The caller holds the kernel lock as the step does.
#define OK_PROCESS_COST_MODEL 1
#define OK_SYSCALL_ORIGIN_MODEL 1
#define OK_NATIVE_VFS_CONTINUATION_MODEL 1
#define OK_FRAME_SYSCALL_MODEL 1 // A frame names its syscall: registers[14], arguments from registers[9].
// A second set of cases runs the sibling's actual step on the other CPU
// (step_* below): its pick, its user entry through enter_unlocked (the kernel
// lock released around a mock trap), the frozen check and put_prev, and the
// dispatch of a kept syscall after the thaw.
#include "native_clock_model.hpp"
#include "ok/fs/page_cache.hpp"
#include "ok/fs/procfs.hpp"
#include "ok/memory/physical_map.hpp"

#include <atomic>
#include <thread>

namespace ok::user::native
{
struct SyscallOriginTestAccess
{
    static u16& borrows(SyscallOrigins& table, memory::KernelEntryStackHandle lease)
    {
        return table.records_[lease.slot].linux_udp_borrows;
    }

    static smp::PerCpuSequence& images(SyscallOrigins& table)
    {
        return table.image_sequence_;
    }

    static bool owns(SyscallOrigins& table, memory::KernelEntryStackHandle lease, u64 pid, u64 tid)
    {
        const auto& identity = table.records_[lease.slot].identity;
        return identity.lease == lease && identity.pid == pid && identity.tid == tid && identity.image != 0;
    }

    static bool live(SyscallOrigins& table, memory::KernelEntryStackHandle lease)
    {
        return table.records_[lease.slot].live || table.records_[lease.slot].bound;
    }
};

struct VfsStatContinuationTestAccess
{
    template <typename Table>
    static smp::PerCpuSequence& images(Table& table)
    {
        return table.images_;
    }
};
} // namespace ok::user::native

ok::Status ok::arch::execution::protect(const AddressSpace&, MappingView mappings)
{
    ++native::process_cost.protects;
    native::process_cost.protected_pages += mappings.size();
    return {};
}

namespace console
{
std::array<char, 4096> text{};
usize size{};

std::string_view view()
{
    return {text.data(), size};
}
} // namespace console

extern "C" void ok_platform_console_write_char(char value)
{
    if (console::size < console::text.size())
    {
        console::text[console::size++] = value;
    }
}

namespace
{
usize checks{};
#define EXPECT(x)                                                                                                      \
    do                                                                                                                 \
    {                                                                                                                  \
        ++checks;                                                                                                      \
        CHECK(x);                                                                                                      \
    } while (false)
constexpr smp::CpuId other_cpu = 1;
constexpr uptr path_address = hw::user_begin + 512;

// A two-segment static native ELF for the configured architecture.
std::array<std::byte, 128 * 1024> elf{};

void put(usize offset, u64 value, usize bytes)
{
    for (usize i = 0; i < bytes; ++i)
    {
        elf[offset + i] = static_cast<std::byte>(value >> (8 * i));
    }
}

void make_elf()
{
    const u16 machine = []
    {
        switch (arch::configured_arch_operations().architecture())
        {
            case arch::Architecture::x86_64:
                return u16{0x3e};
            case arch::Architecture::i386:
                return u16{0x03};
            case arch::Architecture::aarch64:
                return u16{0xb7};
            case arch::Architecture::arm32:
                return u16{0x28};
            case arch::Architecture::rv64:
            case arch::Architecture::rv32:
                return u16{0xf3};
            case arch::Architecture::mips:
            case arch::Architecture::mips64:
                return u16{0x08};
            case arch::Architecture::ppc:
                return u16{0x14};
            case arch::Architecture::loongarch64:
                return u16{0x102};
        }
        return u16{0};
    }();
    const uptr base = hw::user_begin;
    for (usize i = 0; i < 4; ++i)
    {
        elf[i] = static_cast<std::byte>("\x7f"
                                        "ELF"[i]);
    }
    put(4, 2, 1);
    put(5, 1, 1);
    put(6, 1, 1);
    put(16, 2, 2);
    put(18, machine, 2);
    put(20, 1, 4);
    put(24, base + 0x100, 8);
    put(32, 64, 8);
    put(52, 64, 2);
    put(54, 56, 2);
    put(56, 2, 2);
    const std::array<std::array<u64, 7>, 2> segments{
        {{5, 0, base, 512, 4096, 4096, 0}, {6, 4096, base + 0x1000, 16, 4096, 4096, 0}}
    };
    for (usize i = 0; i < segments.size(); ++i)
    {
        const usize at = 64 + i * 56;
        put(at, 1, 4);
        put(at + 4, segments[i][0], 4);
        put(at + 8, segments[i][1], 8);
        put(at + 16, segments[i][2], 8);
        put(at + 24, segments[i][2], 8);
        put(at + 32, segments[i][3], 8);
        put(at + 40, segments[i][4], 8);
        put(at + 48, segments[i][5], 8);
    }
    elf[256] = std::byte{0xc3};
}

struct Group
{
    sched::ProcessId pid{};
    sched::ThreadId sibling{};
};

sched::ProcessControlBlock& process(Kernel& kernel, sched::ProcessId pid)
{
    return *kernel.scheduler().find(pid);
}

sched::ThreadControlBlock& thread(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    return *kernel.scheduler().find_thread(pid, tid);
}

Group create(Kernel& kernel)
{
    native::Arguments arguments;
    CHECK(arguments.push_argv("image"));
    auto image = native::load(kernel, "/image", arguments);
    CHECK(image);
    auto made = kernel.scheduler().create_user_process(
        "exec-eviction",
        kernel.arch().make_user_context({image.value().frame.pc, image.value().frame.sp})
    );
    CHECK(made);
    auto& p = process(kernel, made.value());
    CHECK(native::prepare_native_thread(p.leader()));
    CHECK(native::install(p, image.value()));
    auto sibling = kernel.scheduler().create_thread_prepared(
        p.pid(),
        p.leader().context,
        [](auto& created)
        {
            created.native_active = true;
            return native::prepare_native_thread(created);
        }
    );
    CHECK(sibling);
    CHECK(kernel.scheduler().set_runnable(p.pid()));
    return {p.pid(), sibling.value()};
}

// What CPU `other_cpu` holds while it runs `tid` in user mode.
void run_elsewhere(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    auto& running = thread(kernel, pid, tid);
    EXPECT(kernel.scheduler().mark_on_cpu(pid, tid, other_cpu));
    EXPECT(native::entry_stacks.activate_entry(running.entry_stack, {pid, tid}, other_cpu));
}

// CPU `other_cpu` on its own host thread: it stays in user mode until a
// group transition froze the group (the claimer's kick) or the test lets
// it return, then runs the step's return path under the kernel lock. A
// `syscall` trap stays pending when the group is frozen; `before_return`
// runs first under the kernel lock (another CPU's kill).
class OtherCpu
{
public:
    OtherCpu(
        Kernel& kernel,
        sched::ProcessId pid,
        sched::ThreadId tid,
        bool syscall = false,
        void (*before_return)(Kernel&, sched::ProcessId) = nullptr,
        bool keep_lease = false
    )
        : kernel_(kernel)
        , pid_(pid)
        , tid_(tid)
        , syscall_(syscall)
        , before_(before_return)
        , keep_lease_(keep_lease)
        , cpu_([this] { run(); })
    {
    }

    ~OtherCpu()
    {
        join();
    }

    void release()
    {
        release_.store(true, std::memory_order_release);
    }

    void join()
    {
        release();
        if (cpu_.joinable())
        {
            cpu_.join();
        }
    }

    [[nodiscard]] bool frozen_seen() const
    {
        return frozen_.load(std::memory_order_acquire);
    }

private:
    void run()
    {
        const smp::ScopedHostedCpu hosted{other_cpu};
        while (!release_.load(std::memory_order_acquire) && !kernel_.scheduler().frozen(pid_))
        {
            std::this_thread::yield();
        }
        smp::bkl_lock(); // The post-user relock (enter_unlocked).
        if (before_)
        {
            before_(kernel_, pid_);
        }
        auto& running = thread(kernel_, pid_, tid_);
        if (!keep_lease_)
        {
            CHECK(native::entry_stacks.deactivate_entry(running.entry_stack, {pid_, tid_}, other_cpu));
        }
        const bool frozen = smp::bkl_thread_frozen(pid_);
        if (frozen && syscall_)
        {
            running.syscall_pending = true;
        }
        frozen_.store(frozen, std::memory_order_release);
        kernel_.scheduler().put_prev(other_cpu);
        smp::bkl_unlock();
    }

    Kernel& kernel_;
    sched::ProcessId pid_;
    sched::ThreadId tid_;
    bool syscall_;
    void (*before_)(Kernel&, sched::ProcessId);
    bool keep_lease_;
    std::atomic<bool> release_{false};
    std::atomic<bool> frozen_{false};
    std::thread cpu_;
};

// The caller's step: under the kernel lock, as the step dispatches.
i64 call(Kernel& kernel, sched::ProcessId pid, sched::ThreadId caller, u64 number, uptr argument, bool& complete)
{
    EXPECT(kernel.scheduler().activate_thread(pid, caller));
    EXPECT(kernel.posix().activate(pid));
    complete = true;
    console::size = 0;
    smp::bkl_lock();
    const auto result = native::dispatch(kernel, pid, {number, {argument, 0, 0, 0, 0, 0}}, complete);
    EXPECT(smp::kernel_lock.owned_by_current_cpu());
    smp::bkl_unlock();
    return result;
}

i64 exec(Kernel& kernel, sched::ProcessId pid, sched::ThreadId caller, bool& complete)
{
    return call(kernel, pid, caller, OK_SYS_EXECVE, path_address, complete);
}

// The old eviction report is gone: a quiesced exec takes no entry over.
bool nothing_reported()
{
    return console::view().find("OK_NATIVE_EXEC_EVICT") == std::string_view::npos;
}

// The new image's leader takes the exec caller's CPU (0) and is queued only
// by that step's put_prev: picks take no kernel lock, so a leader queued
// inside exec could start elsewhere before the exec finished.
void step_queues_leader(Kernel& kernel, sched::ProcessId pid)
{
    const auto& leader = process(kernel, pid).leader();
    EXPECT(
        leader.state == sched::ProcessState::runnable && leader.on_cpu == 0 && leader.queued_cpu == sched::no_cpu
        && kernel.scheduler().current_tid(0) == pid
    );
    smp::bkl_lock(); // The exec's step still holds the kernel lock.
    kernel.scheduler().put_prev(0);
    smp::bkl_unlock();
    EXPECT(
        leader.state == sched::ProcessState::runnable && leader.on_cpu == sched::no_cpu
        && leader.queued_cpu != sched::no_cpu && kernel.scheduler().current_tid(0) == 0
    );
}

// A quiesced sibling is off its CPU with its frame, lease and pending call,
// and is queued again once the group thawed.
void thawed(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid, uptr pc, bool pending)
{
    const auto& sibling = thread(kernel, pid, tid);
    EXPECT(!kernel.scheduler().frozen(pid) && kernel.scheduler().transition(pid) == sched::GroupTransition::none);
    EXPECT(sibling.on_cpu == sched::no_cpu && sibling.queued_cpu != sched::no_cpu);
    EXPECT(sibling.native_frame.pc == pc && sibling.syscall_pending == pending);
    EXPECT(native::entry_stacks.validate_inactive(sibling.entry_stack, {pid, tid}));
    EXPECT(!native::entry_stacks.active_on(other_cpu) && kernel.scheduler().current_tid(other_cpu) == 0);
}

struct Snapshot
{
    hw::AddressSpace space{};
    usize threads{};
    memory::KernelEntryStackHandle lease{};
    uptr pc{}, top{};
    smp::CpuId on_cpu{};
    memory::KernelEntryStackAccounting stacks{};
};

Snapshot snapshot(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid)
{
    const auto& running = thread(kernel, pid, tid);
    return {
        process(kernel, pid).resources().native_space,
        process(kernel, pid).record_count(),
        running.entry_stack,
        running.native_frame.pc,
        running.kernel_stack_top,
        running.on_cpu,
        native::entry_stacks.accounting()
    };
}

// Nothing of the sibling or of the group changed but its placement: the
// exec quiesced it and thawed the group again.
void untouched(Kernel& kernel, sched::ProcessId pid, sched::ThreadId tid, const Snapshot& before, bool running = true)
{
    const auto after = snapshot(kernel, pid, tid);
    EXPECT(native::same_space(after.space, before.space) && after.threads == before.threads);
    EXPECT(after.lease == before.lease && after.pc == before.pc && after.top == before.top);
    EXPECT(before.on_cpu == other_cpu && after.on_cpu == sched::no_cpu);
    EXPECT(!native::entry_stacks.active_on(other_cpu) && after.stacks.active_slots == 0);
    EXPECT(after.stacks.leased_slots == before.stacks.leased_slots);
    EXPECT(after.stacks.reservations == before.stacks.reservations && after.stacks.quarantined_slots == 0);
    EXPECT(!kernel.scheduler().frozen(pid) && thread(kernel, pid, tid).queued_cpu != sched::no_cpu);
    if (running)
    {
        EXPECT(native::runtime_status().ok() && native::started);
    }
}

void retire(Kernel& kernel, sched::ProcessId pid)
{
    native::release_process(kernel, pid);
    EXPECT(kernel.scheduler().exit_process(pid, 0));
    EXPECT(kernel.scheduler().reap_orphans());
}

// exec quiesces the group first (spec 4.8): every refusal comes after the
// sibling left its CPU, and thaws the group. The sibling keeps its frame
// and its trapped syscall, and is queued again; no user progress is lost.
void refused_exec_thaws_sibling(Kernel& kernel)
{
    const auto g = create(kernel);
    thread(kernel, g.pid, g.sibling).native_frame.pc = hw::user_begin + 0x123;
    bool complete{};
    const auto refuse = [&](auto&& arm, auto&& disarm, bool keep_lease = false)
    {
        run_elsewhere(kernel, g.pid, g.sibling);
        const auto before = snapshot(kernel, g.pid, g.sibling);
        arm();
        {
            OtherCpu cpu{kernel, g.pid, g.sibling, true, nullptr, keep_lease};
            EXPECT(exec(kernel, g.pid, g.pid, complete) < 0 && complete && nothing_reported());
            cpu.join();
            EXPECT(cpu.frozen_seen());
        }
        disarm();
        if (keep_lease)
        {
            EXPECT(
                native::entry_stacks
                    .deactivate_entry(thread(kernel, g.pid, g.sibling).entry_stack, {g.pid, g.sibling}, other_cpu)
            );
        }
        untouched(kernel, g.pid, g.sibling, before);
        thawed(kernel, g.pid, g.sibling, hw::user_begin + 0x123, true);
        thread(kernel, g.pid, g.sibling).syscall_pending = false;
    };
    // Scheduler preflight: a prepared UNIX receive refuses exec.
    refuse(
        [&] { process(kernel, g.pid).resources().unix_receive_operations = 1; },
        [&] { process(kernel, g.pid).resources().unix_receive_operations = 0; }
    );
    // Entry stack preparation: the caller's stack top disagrees with its lease.
    refuse(
        [&] { thread(kernel, g.pid, g.pid).kernel_stack_top ^= 16; },
        [&] { thread(kernel, g.pid, g.pid).kernel_stack_top ^= 16; }
    );
    // A sibling whose lease is still active after the quiesce (a step that
    // did not deactivate it) refuses the commit's escrow.
    refuse([] {}, [] {}, true);
    retire(kernel, g.pid);
}

// The caller is the leader; the sibling in user mode on CPU 1 leaves it at
// the claimer's kick, while the caller holds the kernel lock (it is released
// for the wait), and is erased by the commit. Its trapped execve, a second
// exec of the group, stays pending and never runs (Linux de_thread).
void exec_quiesces_sibling(Kernel& kernel)
{
    const auto g = create(kernel);
    const auto old_space = process(kernel, g.pid).resources().native_space;
    const auto leader_lease = thread(kernel, g.pid, g.pid).entry_stack;
    const auto sibling_lease = thread(kernel, g.pid, g.sibling).entry_stack;
    run_elsewhere(kernel, g.pid, g.sibling);
    const auto stacks = native::entry_stacks.accounting();
    bool complete{};
    {
        OtherCpu cpu{kernel, g.pid, g.sibling, true};
        EXPECT(exec(kernel, g.pid, g.pid, complete) == 0 && !complete && nothing_reported());
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.record_count() == 1 && p.leader().tid == g.pid && p.leader().entry_stack == leader_lease);
    EXPECT(!native::same_space(old_space, p.resources().native_space));
    EXPECT(!kernel.scheduler().frozen(g.pid) && kernel.scheduler().transition(g.pid) == sched::GroupTransition::none);
    EXPECT(!native::entry_stacks.active_on(other_cpu) && native::entry_stacks.accounting().active_slots == 0);
    EXPECT(native::entry_stacks.accounting().leased_slots == stacks.leased_slots - 1);
    EXPECT(!native::entry_stacks.validate_inactive(sibling_lease, {g.pid, g.sibling}));
    EXPECT(!kernel.scheduler().find_thread(g.pid, g.sibling) && kernel.scheduler().current_tid(other_cpu) == 0);
    retire(kernel, g.pid);
}

// A sibling calls exec while the leader runs on CPU 1: the leader's lease
// becomes the new image's, and the caller's is released.
void exec_quiesces_leader(Kernel& kernel)
{
    const auto g = create(kernel);
    const auto leader_lease = thread(kernel, g.pid, g.pid).entry_stack;
    const auto caller_lease = thread(kernel, g.pid, g.sibling).entry_stack;
    run_elsewhere(kernel, g.pid, g.pid);
    bool complete{};
    {
        OtherCpu cpu{kernel, g.pid, g.pid};
        EXPECT(exec(kernel, g.pid, g.sibling, complete) == 0 && !complete && nothing_reported());
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.record_count() == 1 && p.leader().tid == g.pid && p.leader().entry_stack == leader_lease);
    step_queues_leader(kernel, g.pid);
    EXPECT(native::entry_stacks.validate_inactive(leader_lease, {g.pid, g.pid}));
    EXPECT(!native::entry_stacks.validate_inactive(caller_lease, {g.pid, g.sibling}));
    EXPECT(native::entry_stacks.accounting().active_slots == 0);
    retire(kernel, g.pid);
}

// Without a thread on another CPU nothing waits, as on one CPU.
void exec_without_other_cpu(Kernel& kernel)
{
    const auto g = create(kernel);
    bool complete{};
    EXPECT(exec(kernel, g.pid, g.sibling, complete) == 0 && !complete && nothing_reported());
    EXPECT(process(kernel, g.pid).record_count() == 1 && !kernel.scheduler().frozen(g.pid));
    retire(kernel, g.pid);
}

// Exit beats exec (spec 4.8): a kill from another CPU lands while the exec
// claimer waits with the kernel lock released. The exec's commit check finds
// the pending exit, and the caller exits the group in place of the exec.
void kill_from_other_cpu(Kernel& kernel, sched::ProcessId pid)
{
    native::request_group_exit(kernel, pid, {0, 9});
}

// The reader sees the frozen image until commit. A kill during the
// unlocked load supersedes it before the replacement becomes visible.
void inspect_unpublished_exec(Kernel& kernel)
{
    const auto g = create(kernel);
    static Kernel* instance;
    static sched::ProcessId target;
    static usize pages, loads, drains;
    instance = &kernel;
    target = g.pid;
    pages = process(kernel, g.pid).resources().native_pages.size();
    loads = drains = 0;
    EXPECT(pages && kernel.scheduler().activate_thread(g.pid, g.pid));
    EXPECT(kernel.posix().activate(g.pid));
    smp::hosted_process_work = [](smp::ProcessPhase phase)
    {
        EXPECT(!smp::kernel_lock.owned_by_current_cpu() && !native::signal_gate.owned_by_current_cpu());
        std::thread reader(
            [phase]
            {
                const smp::ScopedHostedCpu peer{other_cpu};
                const auto source = kernel_proc_source(*instance);
                fs::ProcProcess view;
                EXPECT(source.process(source.context, target, view));
                EXPECT(view.pid == target && view.virtual_pages == pages && view.state != 'Z');
                const smp::BklGuard lock;
                const native::SignalHold signals;
                EXPECT(instance->scheduler().frozen(target));
                if (phase == smp::ProcessPhase::image)
                {
                    ++loads;
                    EXPECT(
                        view.threads == 2 && instance->scheduler().transition(target) == sched::GroupTransition::exec
                    );
                    kill_from_other_cpu(*instance, target);
                }
                else
                {
                    EXPECT(phase == smp::ProcessPhase::destroy);
                    ++drains;
                    EXPECT(instance->scheduler().transition(target) == sched::GroupTransition::exit);
                }
            }
        );
        reader.join();
    };
    bool complete = true;
    {
        const smp::BklGuard lock;
        const native::SignalHold signals;
        EXPECT(
            native::dispatch(kernel, g.pid, {OK_SYS_EXECVE, {path_address, 0, 0, 0, 0, 0}}, complete) == 0 && !complete
        );
    }
    smp::hosted_process_work = nullptr;
    EXPECT(loads == 1 && drains == 2);
    const auto source = kernel_proc_source(kernel);
    fs::ProcProcess view;
    EXPECT(source.process(source.context, g.pid, view) && view.state == 'Z' && !view.virtual_pages);
    EXPECT(process(kernel, g.pid).wait_status() == 9 && kernel.scheduler().reap_orphans());
    EXPECT(!source.process(source.context, g.pid, view));
}

void exit_beats_exec(Kernel& kernel)
{
    const auto g = create(kernel);
    const auto old_space = process(kernel, g.pid).resources().native_space;
    run_elsewhere(kernel, g.pid, g.sibling);
    bool complete{};
    {
        OtherCpu cpu{kernel, g.pid, g.sibling, false, kill_from_other_cpu};
        EXPECT(exec(kernel, g.pid, g.pid, complete) == 0 && !complete && nothing_reported());
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.state() == sched::ProcessState::zombie && p.wait_status() == 9);
    EXPECT(!p.resources().native_space.root && !native::same_space(old_space, p.resources().native_space));
    for (const auto& member : p.thread_records())
    {
        EXPECT(!member.entry_stack.pool && !member.native_active);
    }
    EXPECT(native::entry_stacks.accounting().active_slots == 0 && kernel.scheduler().current_tid(other_cpu) == 0);
    EXPECT(kernel.scheduler().reap_orphans());
}

// exit_group with a sibling in user mode on CPU 1 (spec 4.8): the caller
// claims exit and waits with the kernel lock released; the sibling's frozen
// check takes it off its CPU, and the group retires every lease.
void exit_group_quiesces_sibling(Kernel& kernel)
{
    const auto g = create(kernel);
    run_elsewhere(kernel, g.pid, g.sibling);
    bool complete{};
    {
        OtherCpu cpu{kernel, g.pid, g.sibling, true};
        EXPECT(call(kernel, g.pid, g.pid, OK_SYS_EXIT_GROUP, 5, complete) == 0 && !complete);
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.state() == sched::ProcessState::zombie && p.exit_code() == 5);
    for (const auto& member : p.thread_records())
    {
        EXPECT(!member.entry_stack.pool && !member.native_active);
    }
    EXPECT(native::entry_stacks.accounting().active_slots == 0 && kernel.scheduler().current_tid(other_cpu) == 0);
    EXPECT(kernel.scheduler().reap_orphans());
}

// exit_group under the kernel lock and the signal gate (WP7b: the step takes
// the gate for a locked process call) while the sibling on CPU 1 makes a
// signal call without the kernel lock, which needs the gate: the quiesce
// releases the gate with the kernel lock while it waits (rule W0), so the
// sibling's call finishes, its step's put_prev takes it off CPU 1 and the
// exit completes. Holding the gate across the wait would leave CPU 1
// spinning for it and the quiesce waiting for CPU 1.
void exit_group_releases_signal_gate(Kernel& kernel)
{
    const auto g = create(kernel);
    run_elsewhere(kernel, g.pid, g.sibling);
    std::atomic<bool> gated{false};
    std::thread cpu(
        [&]
        {
            const smp::ScopedHostedCpu hosted{other_cpu};
            while (!kernel.scheduler().frozen(g.pid))
            {
                std::this_thread::yield();
            }
            {
                // The free signal call, as the step dispatches it: no kernel lock.
                const native::SignalHold signals;
                EXPECT(native::signal_gate.owned_by_current_cpu() && !smp::kernel_lock.owned_by_current_cpu());
                gated.store(true, std::memory_order_release);
            }
            auto& running = thread(kernel, g.pid, g.sibling);
            CHECK(native::entry_stacks.deactivate_entry(running.entry_stack, {g.pid, g.sibling}, other_cpu));
            kernel.scheduler().put_prev(other_cpu);
        }
    );
    EXPECT(kernel.scheduler().activate_thread(g.pid, g.pid));
    EXPECT(kernel.posix().activate(g.pid));
    bool complete = true;
    smp::bkl_lock();
    i64 result{};
    {
        const native::SignalHold signals;
        result = native::dispatch(kernel, g.pid, {OK_SYS_EXIT_GROUP, {6, 0, 0, 0, 0, 0}}, complete);
        // Taken again, in rank order, after the wait.
        EXPECT(native::signal_gate.owned_by_current_cpu());
    }
    EXPECT(smp::kernel_lock.owned_by_current_cpu());
    smp::bkl_unlock();
    cpu.join();
    EXPECT(result == 0 && !complete && gated.load());
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.state() == sched::ProcessState::zombie && p.exit_code() == 6);
    EXPECT(native::entry_stacks.accounting().active_slots == 0 && kernel.scheduler().current_tid(other_cpu) == 0);
    EXPECT(kernel.scheduler().reap_orphans());
}

// The checks that predict a retirement or install step fail only on an
// invariant breach. They stop the runtime as that step's failure did after the
// scheduler commit: exec returns without writing the caller's frame. Nothing
// was committed: the quiesced sibling is thawed with its frame, the group is
// as it was.
void expect_stopped(
    Kernel& kernel,
    sched::ProcessId pid,
    sched::ThreadId caller,
    bool elsewhere,
    sched::ThreadId sibling
)
{
    const auto space = process(kernel, pid).resources().native_space;
    const auto threads = process(kernel, pid).record_count();
    const auto pc = thread(kernel, pid, caller).native_frame.pc;
    bool complete{};
    if (elsewhere)
    {
        run_elsewhere(kernel, pid, sibling);
        OtherCpu cpu{kernel, pid, sibling};
        EXPECT(exec(kernel, pid, caller, complete) == 0 && !complete && nothing_reported());
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    else
    {
        EXPECT(exec(kernel, pid, caller, complete) == 0 && !complete && nothing_reported());
    }
    EXPECT(!native::runtime_status().ok() && !native::started);
    EXPECT(native::same_space(process(kernel, pid).resources().native_space, space));
    EXPECT(process(kernel, pid).record_count() == threads && thread(kernel, pid, caller).native_frame.pc == pc);
    EXPECT(!kernel.scheduler().frozen(pid) && kernel.scheduler().current_tid(other_cpu) == 0);
    native::runtime_failure = Status::success();
    native::started = true;
}

void breach_after_quiesce_stops(Kernel& kernel)
{
    const auto g = create(kernel);
    thread(kernel, g.pid, g.sibling).native_frame.pc = hw::user_begin + 0x123;
    const auto leader_lease = thread(kernel, g.pid, g.pid).entry_stack;
    // A futex wait whose object no longer resolves (cancel_futex).
    auto& futex = native::futex_waits.back();
    futex = {g.pid, g.sibling, {&native::futex_objects, 0, 0, ~u64{0}}};
    expect_stopped(kernel, g.pid, g.pid, true, g.sibling);
    thawed(kernel, g.pid, g.sibling, hw::user_begin + 0x123, false);
    futex = {};
    // A native UDP receive whose object no longer resolves.
    auto& udp = native::native_udp_receive_waits.back();
    udp = {g.pid, g.sibling, {&native::native_udp_receive_objects, 0, 0, ~u64{0}}};
    expect_stopped(kernel, g.pid, g.pid, true, g.sibling);
    thawed(kernel, g.pid, g.sibling, hw::user_begin + 0x123, false);
    udp = {};
    // A live Linux UDP borrow on the new leader's syscall origin record.
    auto& borrows = native::SyscallOriginTestAccess::borrows(native::syscall_origins, leader_lease);
    borrows = 1;
    expect_stopped(kernel, g.pid, g.pid, true, g.sibling);
    thawed(kernel, g.pid, g.sibling, hw::user_begin + 0x123, false);
    borrows = 0;
    // Exhausted syscall origin and VFS continuation image sequences.
    // (The sequences are per CPU: the calling CPU's count is exhausted.)
    auto& origin_images = native::SyscallOriginTestAccess::images(native::syscall_origins);
    const auto origin_saved = origin_images.exchange_count(smp::PerCpuSequence::limit);
    expect_stopped(kernel, g.pid, g.pid, true, g.sibling);
    thawed(kernel, g.pid, g.sibling, hw::user_begin + 0x123, false);
    origin_images.exchange_count(origin_saved);
    auto& vfs_images = native::VfsStatContinuationTestAccess::images(native::vfs_continuations);
    const auto vfs_saved = vfs_images.exchange_count(smp::PerCpuSequence::limit);
    expect_stopped(kernel, g.pid, g.pid, true, g.sibling);
    thawed(kernel, g.pid, g.sibling, hw::user_begin + 0x123, false);
    vfs_images.exchange_count(vfs_saved);
    // On one CPU the same breach stops the runtime the same way.
    futex = {g.pid, g.sibling, {&native::futex_objects, 0, 0, ~u64{0}}};
    expect_stopped(kernel, g.pid, g.sibling, false, g.pid);
    futex = {};
    retire(kernel, g.pid);
}

// The one refusal a program can reach after its leader exited: no entry stack
// lease is left for the new leader. The sibling on the other CPU was
// quiesced and is thawed with its frame; once a lease is free the same exec
// quiesces it again and succeeds.
void leaseless_leader_exec(Kernel& kernel)
{
    const auto g = create(kernel);
    auto caller = kernel.scheduler().create_thread_prepared(
        g.pid,
        thread(kernel, g.pid, g.pid).context,
        [](auto& created)
        {
            created.native_active = true;
            return native::prepare_native_thread(created);
        }
    );
    EXPECT(caller);
    EXPECT(native::retire_native_thread(thread(kernel, g.pid, g.pid)));
    EXPECT(kernel.scheduler().exit_thread(g.pid, g.pid));
    const auto sibling_lease = thread(kernel, g.pid, g.sibling).entry_stack;
    const auto caller_lease = thread(kernel, g.pid, caller.value()).entry_stack;
    run_elsewhere(kernel, g.pid, g.sibling);
    const auto before = snapshot(kernel, g.pid, g.sibling);
    const auto leased = native::entry_stacks.accounting().leased_slots;
    std::array<memory::KernelEntryStackHandle, memory::KernelEntryStackPool::fixture_slots> holds{};
    usize held{};
    for (; held < holds.size(); ++held)
    {
        auto reserved = native::entry_stacks.reserve({1000 + held, 1000 + held});
        if (!reserved)
        {
            break;
        }
        holds[held] = reserved.value();
    }
    EXPECT(held && native::entry_stacks.accounting().leased_slots == memory::KernelEntryStackPool::fixture_slots);
    const auto full = snapshot(kernel, g.pid, g.sibling);
    bool complete{};
    {
        OtherCpu cpu{kernel, g.pid, g.sibling};
        const auto refused = exec(kernel, g.pid, caller.value(), complete);
        EXPECT(refused < 0 && complete && nothing_reported());
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    untouched(kernel, g.pid, g.sibling, full);
    EXPECT(native::entry_stacks.accounting().releases == full.stacks.releases);
    for (usize i = 0; i < held; ++i)
    {
        EXPECT(native::entry_stacks.release(holds[i], {1000 + i, 1000 + i}));
    }
    EXPECT(native::entry_stacks.accounting().leased_slots == leased);
    run_elsewhere(kernel, g.pid, g.sibling);
    {
        OtherCpu cpu{kernel, g.pid, g.sibling};
        EXPECT(exec(kernel, g.pid, caller.value(), complete) == 0 && !complete && nothing_reported());
        cpu.join();
        EXPECT(cpu.frozen_seen());
    }
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.record_count() == 1 && p.leader().tid == g.pid && p.leader().entry_stack.pool);
    EXPECT(p.leader().entry_stack != sibling_lease && p.leader().entry_stack != caller_lease);
    // The revived leader is queued: nothing else would select the new image.
    step_queues_leader(kernel, g.pid);
    EXPECT(!native::entry_stacks.validate_inactive(sibling_lease, {g.pid, g.sibling}));
    EXPECT(!native::entry_stacks.validate_inactive(caller_lease, {g.pid, caller.value()}));
    EXPECT(
        native::entry_stacks.accounting().active_slots == 0
        && native::entry_stacks.accounting().leased_slots == leased - 1
    );
    static_cast<void>(before);
    retire(kernel, g.pid);
}

// The leader waits in a CPU hotplug write when a sibling calls exec. The
// leader's TCB, lease and wait ticket carry over to the new image, so its
// request goes with the old image: the new image never sees its result. The
// new image's only thread keeps the caller's affinity, not the leader's.
void exec_drops_leader_hotplug_request(Kernel& kernel)
{
    // CPU 1 is online for the service's checks.
    smp::cpu_record(1).state.store(static_cast<u8>(smp::CpuState::online));
    smp::detail::online.store(0x3);
    smp::detail::started.store(0x3);
    const auto g = create(kernel);
    constexpr uptr text = hw::user_begin + 640;
    std::memcpy(mock::memory.data() + (text - hw::user_begin), "0\n", 2);
    const auto before = smp::hotplug::statistics();
    // The process's activation picks a thread; then the leader is made current.
    EXPECT(kernel.posix().activate(g.pid));
    EXPECT(kernel.scheduler().activate_thread(g.pid, g.pid));
    EXPECT(kernel.scheduler().current_tid(0) == g.pid);
    bool complete = true;
    EXPECT(native::cpu_control_write(kernel, g.pid, 1, text, 2, complete) == 0 && !complete);
    const auto& leader = thread(kernel, g.pid, g.pid);
    const auto ticket = leader.wait_registration.ticket();
    EXPECT(leader.state == sched::ProcessState::blocked && leader.wait_reason == sched::ThreadWaitReason::cpu_hotplug);
    EXPECT(leader.wait_registration.pending(ticket) && smp::hotplug::pending() == 1);
    // The blocked leader is confined to CPU 1; the caller runs on CPU 0.
    kernel.scheduler().store_thread_affinity(process(kernel, g.pid), thread(kernel, g.pid, g.pid), 0x2);
    kernel.scheduler().store_thread_affinity(process(kernel, g.pid), thread(kernel, g.pid, g.sibling), 0x1);
    EXPECT(kernel.posix().activate(0));
    EXPECT(exec(kernel, g.pid, g.sibling, complete) == 0 && !complete && nothing_reported());
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.record_count() == 1 && p.leader().tid == g.pid);
    EXPECT(p.leader().wait_registration.ticket() == ticket && !p.leader().wait_registration.active());
    // The parked leader carries the new image: nothing but its queue entry
    // would select it, and its placement mirrors match.
    step_queues_leader(kernel, g.pid);
    EXPECT(kernel.scheduler().audit_queues() == 0);
    EXPECT(kernel.scheduler().thread_affinity(p, p.leader()) == 0x1);
    EXPECT(smp::hotplug::pending() == 0 && !smp::hotplug::finished(p.leader().entry_stack.slot));
    EXPECT(!smp::hotplug::consume(p.leader().entry_stack.slot, ticket));
    EXPECT(smp::hotplug::statistics().dropped_waiting == before.dropped_waiting + 1);
    EXPECT(native::cpu_control_resume(p.leader()) == std::nullopt);
    retire(kernel, g.pid);
    smp::detail::started.store(0x1);
    smp::detail::online.store(0x1);
    smp::cpu_record(1).state.store(static_cast<u8>(smp::CpuState::offline));
}

// The rescue kill (Kernel::kill_process on CPU 0's kernel loop) never waits
// (spec 4.8, WP7b). While CPU 1 exits the group under its own claim (a
// legacy scan's delivery), the kill returns at once, interrupted: the group's
// exit is CPU 1's, and the process is reaped after it completed. With a
// thread of the group on CPU 1 the kill sets the pending exit that thread
// applies at its next pick, and returns at once too; a group none of whose
// threads is on a CPU ends at once, under CPU 0's claim.
void kill_never_waits(Kernel& kernel)
{
    smp::detail::online.store(0x3);
    const auto g = create(kernel);
    using Outcome = sched::SchedulerState::ClaimOutcome;
    const auto cpu1 = sched::SchedulerState::kernel_claimer(other_cpu);
    EXPECT(kernel.scheduler().claim_transition(g.pid, cpu1, sched::GroupTransition::exit).outcome == Outcome::claimed);
    EXPECT(kernel.posix().activate(0));
    smp::bkl_lock();
    const auto before = smp::check_total(smp::KernelCheck::quiesce_timeouts);
    EXPECT(native::terminate_native_process(kernel, g.pid, 9).code() == StatusCode::interrupted);
    EXPECT(smp::kernel_lock.owned_by_current_cpu() && native::runtime_status().ok());
    smp::bkl_unlock();
    EXPECT(process(kernel, g.pid).state() != sched::ProcessState::zombie);
    {
        const smp::ScopedHostedCpu hosted{other_cpu};
        smp::bkl_lock();
        native::finish(kernel, g.pid, 0, 9);
        smp::bkl_unlock();
    }
    EXPECT(smp::check_total(smp::KernelCheck::quiesce_timeouts) == before);
    EXPECT(process(kernel, g.pid).state() == sched::ProcessState::zombie && process(kernel, g.pid).wait_status() == 9);
    EXPECT(kernel.scheduler().reap_process(g.pid));
    // A thread of the group runs on CPU 1: a pending exit, no wait.
    const auto h = create(kernel);
    EXPECT(kernel.posix().activate(0));
    {
        const smp::ScopedHostedCpu hosted{other_cpu};
        EXPECT(kernel.scheduler().pick(other_cpu) && kernel.scheduler().current_tid(other_cpu) == h.pid);
    }
    smp::bkl_lock();
    EXPECT(native::terminate_native_process(kernel, h.pid, 9).code() == StatusCode::interrupted);
    smp::bkl_unlock();
    const auto owed = kernel.scheduler().pending_exit(h.pid);
    EXPECT(owed && owed->signal == 9 && process(kernel, h.pid).state() != sched::ProcessState::zombie);
    {
        // The thread leaves its CPU and its next pick applies the exit.
        const smp::ScopedHostedCpu hosted{other_cpu};
        kernel.scheduler().put_prev(other_cpu);
        smp::bkl_lock();
        EXPECT(native::deliver_pending_exit(kernel, h.pid));
        smp::bkl_unlock();
    }
    EXPECT(process(kernel, h.pid).state() == sched::ProcessState::zombie && process(kernel, h.pid).wait_status() == 9);
    EXPECT(kernel.scheduler().reap_process(h.pid));
    // Nothing of the group on a CPU and no transition: it ends at once.
    smp::detail::online.store(0x1);
    const auto k = create(kernel);
    EXPECT(kernel.posix().activate(0));
    smp::bkl_lock();
    EXPECT(native::terminate_native_process(kernel, k.pid, 9));
    smp::bkl_unlock();
    EXPECT(process(kernel, k.pid).state() == sched::ProcessState::zombie && kernel.scheduler().reap_process(k.pid));
}

// The sibling's actual step on CPU 1 (spec 4.8). It picks the sibling,
// enters user mode through enter_unlocked, which releases the kernel lock
// around the mock entry, and stays there until the group is frozen; then the
// trap returns, the post-user relock takes the kernel lock the exec released
// for its wait, the frozen check skips trap handling and dispatch, and
// put_prev takes the thread off the CPU.
std::atomic<bool> in_user{false};
std::atomic<sched::ProcessId> hold_pid{0};

void hold_in_user(hw::AddressSpace&, hw::UserFrame&, const hw::KernelEntryStackView&)
{
    in_user.store(true, std::memory_order_release);
    if (const auto pid = hold_pid.load(std::memory_order_acquire))
    {
        while (!native::runtime_kernel->scheduler().frozen(pid))
        {
            std::this_thread::yield();
        }
    }
}

bool step_on_other_cpu(Kernel& kernel)
{
    bool stepped{};
    std::thread cpu(
        [&]
        {
            const smp::ScopedHostedCpu hosted{other_cpu};
            smp::bkl_lock();
            stepped = native::step(kernel);
            smp::bkl_unlock();
        }
    );
    cpu.join();
    return stepped;
}

// The sibling may run only on CPU 1 and the caller only on CPU 0; the
// sibling's entry is in CPU 1's queue.
void confine(Kernel& kernel, const Group& g)
{
    auto& p = process(kernel, g.pid);
    kernel.scheduler().store_thread_affinity(p, thread(kernel, g.pid, g.pid), 0x1);
    kernel.scheduler().store_thread_affinity(p, thread(kernel, g.pid, g.sibling), 0x2);
    for (const smp::CpuId cpu : {smp::CpuId{0}, other_cpu})
    {
        while (kernel.scheduler().dequeue_thread(cpu))
        {
        }
    }
    EXPECT(kernel.scheduler().enqueue_thread(g.pid, g.sibling));
    EXPECT(kernel.scheduler().enqueue_thread(g.pid, g.pid));
    EXPECT(thread(kernel, g.pid, g.sibling).queued_cpu == other_cpu);
}

constexpr uptr sibling_pc = hw::user_begin + 0x123;
constexpr uptr untouched_result = 0x5a5a;

bool mips_profile()
{
    const auto architecture = arch::configured_arch_operations().architecture();
    return architecture == arch::Architecture::mips || architecture == arch::Architecture::mips64;
}

hw::Trap trap_of(hw::TrapKind kind)
{
    // On MIPS the syscall sits in a branch delay slot (Cause.BD, ExcCode 8).
    if (kind == hw::TrapKind::syscall && mips_profile())
    {
        return {kind, 8, (8u << 2) | 0x80000000u};
    }
    return {kind, 256};
}

// Runs the sibling's step on CPU 1 while the caller's exec runs on CPU 0
// holding the kernel lock; returns the exec's result.
i64 exec_against_step(Kernel& kernel, const Group& g, bool& complete)
{
    in_user.store(false);
    hold_pid.store(g.pid);
    mock::owned_hook = hold_in_user;
    i64 result{};
    {
        bool stepped{};
        std::thread cpu(
            [&]
            {
                const smp::ScopedHostedCpu hosted{other_cpu};
                smp::bkl_lock();
                stepped = native::step(kernel);
                smp::bkl_unlock();
            }
        );
        while (!in_user.load(std::memory_order_acquire))
        {
            std::this_thread::yield();
        }
        result = exec(kernel, g.pid, g.pid, complete);
        cpu.join();
        EXPECT(stepped);
    }
    mock::owned_hook = nullptr;
    hold_pid.store(0);
    return result;
}

// exec refused after its quiesce, for each trap the sibling may take while
// frozen: the step kept the frame (a syscall stays pending without
// dispatch, as its trap; a timer tick is counted; a fault is taken again)
// and the thaw queued the sibling on CPU 1. Its next step dispatches the
// kept syscall exactly once, as the trap it was, without entering user mode;
// after any other trap it enters user mode again.
void step_frozen_sibling_thaws(Kernel& kernel, hw::TrapKind kind)
{
    const auto g = create(kernel);
    confine(kernel, g);
    auto& sibling = thread(kernel, g.pid, g.sibling);
    sibling.native_frame.pc = sibling_pc;
    sibling.native_frame.registers[14] = OK_SYS_GETPID;
    sibling.native_frame.registers[0] = untouched_result;
    const bool syscall = kind == hw::TrapKind::syscall;
    const auto ticks = sibling.cpu_time_ticks;
    mock::entry_trap = trap_of(kind);
    const auto entries = mock::entries;
    const auto skips = smp::evidence_cpus[other_cpu].frozen_skips.load();
    const auto waits = smp::evidence_cpus[0].group_waits.load();
    process(kernel, g.pid).resources().unix_receive_operations = 1; // exec refuses after its quiesce.
    bool complete{};
    EXPECT(exec_against_step(kernel, g, complete) < 0 && complete && nothing_reported());
    process(kernel, g.pid).resources().unix_receive_operations = 0;
    EXPECT(mock::entries == entries + 1);
    EXPECT(smp::evidence_cpus[other_cpu].frozen_skips.load() == skips + 1);
    EXPECT(smp::evidence_cpus[0].group_waits.load() == waits + 1);
    thawed(kernel, g.pid, g.sibling, sibling_pc, syscall);
    EXPECT(sibling.queued_cpu == other_cpu);
    EXPECT(sibling.syscall_deferred == syscall && sibling.syscall_delay_slot == (syscall && mips_profile()));
    EXPECT(sibling.native_frame.registers[0] == untouched_result);
    // Its dispatch counts one tick; a timer trap kept by the frozen check, one more.
    EXPECT(sibling.cpu_time_ticks == ticks + 1 + (kind == hw::TrapKind::timer ? 1 : 0));
    // The thawed sibling's next step on CPU 1.
    mock::entry_trap = {hw::TrapKind::timer};
    EXPECT(step_on_other_cpu(kernel));
    EXPECT(native::runtime_status().ok() && native::started);
    if (syscall)
    {
        EXPECT(mock::entries == entries + 1);
        EXPECT(sibling.native_frame.registers[0] == g.pid);
        EXPECT(!sibling.syscall_pending && !sibling.syscall_deferred && !sibling.syscall_delay_slot);
    }
    else
    {
        EXPECT(mock::entries == entries + 2 && !sibling.syscall_pending);
    }
    EXPECT(sibling.on_cpu == sched::no_cpu && kernel.scheduler().current_tid(other_cpu) == 0);
    EXPECT(!native::entry_stacks.active_on(other_cpu));
    retire(kernel, g.pid);
}

// exec commits with the sibling quiesced by its own step: the sibling's
// trapped syscall (its origin record staged at its entry, never dispatched)
// goes with the old image, and its lease and records are released.
void step_sibling_erased_by_exec(Kernel& kernel)
{
    const auto g = create(kernel);
    confine(kernel, g);
    auto& sibling = thread(kernel, g.pid, g.sibling);
    const auto sibling_lease = sibling.entry_stack;
    sibling.native_frame.registers[14] = OK_SYS_GETPID;
    EXPECT(native::SyscallOriginTestAccess::owns(native::syscall_origins, sibling_lease, g.pid, g.sibling));
    mock::entry_trap = trap_of(hw::TrapKind::syscall);
    bool complete{};
    EXPECT(exec_against_step(kernel, g, complete) == 0 && !complete && nothing_reported());
    EXPECT(native::runtime_status().ok() && native::started);
    auto& p = process(kernel, g.pid);
    EXPECT(p.record_count() == 1 && p.leader().tid == g.pid && !kernel.scheduler().frozen(g.pid));
    EXPECT(!kernel.scheduler().find_thread(g.pid, g.sibling) && kernel.scheduler().current_tid(other_cpu) == 0);
    EXPECT(!native::entry_stacks.validate_inactive(sibling_lease, {g.pid, g.sibling}));
    // The old image's origin records are revoked (exec's revoke_process); the
    // slot's record is reset when its lease is prepared again.
    EXPECT(!native::SyscallOriginTestAccess::live(native::syscall_origins, sibling_lease));
    EXPECT(native::entry_stacks.accounting().active_slots == 0);
    retire(kernel, g.pid);
}

// A kill accepted before an exit_group decides the group's status (Linux
// do_group_exit after SIGNAL_GROUP_EXIT): the kill lands while the caller
// already trapped exit_group(0), which then exits with SIGKILL.
void exit_group_after_kill_reports_kill(Kernel& kernel)
{
    const auto g = create(kernel);
    native::request_group_exit(kernel, g.pid, {0, 9});
    bool complete{};
    EXPECT(call(kernel, g.pid, g.pid, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
    auto& p = process(kernel, g.pid);
    EXPECT(p.state() == sched::ProcessState::zombie && p.wait_status() == 9);
    EXPECT(kernel.scheduler().reap_orphans());
}

// A CPU running no thread of the group claims with its own identity: a
// second such exit claim while the first waits is another's, never its own,
// and leaves the group to the first.
void kernel_claimers_are_distinct(Kernel& kernel)
{
    const auto g = create(kernel);
    run_elsewhere(kernel, g.pid, g.sibling);
    using Outcome = sched::SchedulerState::ClaimOutcome;
    const auto first = sched::SchedulerState::kernel_claimer(0);
    const auto second = sched::SchedulerState::kernel_claimer(1);
    EXPECT(first != second && first > sched::max_task_id && second > sched::max_task_id);
    EXPECT(kernel.scheduler().claim_transition(g.pid, first, sched::GroupTransition::exit).outcome == Outcome::claimed);
    EXPECT(
        kernel.scheduler().claim_transition(g.pid, second, sched::GroupTransition::exit).outcome == Outcome::exit_held
    );
    EXPECT(kernel.scheduler().claim_transition(g.pid, first, sched::GroupTransition::exit).outcome == Outcome::held);
    EXPECT(!kernel.scheduler().group_quiesced(g.pid, first));
    EXPECT(
        native::entry_stacks
            .deactivate_entry(thread(kernel, g.pid, g.sibling).entry_stack, {g.pid, g.sibling}, other_cpu)
    );
    {
        const smp::ScopedHostedCpu hosted{other_cpu};
        kernel.scheduler().put_prev(other_cpu);
    }
    EXPECT(kernel.scheduler().group_quiesced(g.pid, first));
    // CPU 0's own exit of the group (no thread of it current) is the held claim.
    EXPECT(kernel.posix().activate(0));
    native::finish(kernel, g.pid, 3);
    EXPECT(native::runtime_status().ok() && process(kernel, g.pid).state() == sched::ProcessState::zombie);
    EXPECT(process(kernel, g.pid).exit_code() == 3);
    EXPECT(kernel.scheduler().reap_orphans());
}

// A PIE and its interpreter, both with a large non-loadable tail.
#ifdef OK_ARCH_TARGET_X86_64
void dynamic_files(Kernel& kernel)
{
    static struct Entropy final : driver::EntropySource
    {
        Status fill(std::span<std::byte> bytes) override
        {
            for (auto& byte : bytes)
            {
                byte = std::byte{1};
            }
            return {};
        }
    } entropy;

    kernel.posix().set_entropy_source(&entropy);
    static auto main_file = elf;
    static auto interpreter = elf;
    put(7, 3, 1);
    put(16, 3, 2);
    put(24, 448, 8);
    put(80, 0, 8);
    put(136, 4096, 8);
    auto header = [](usize i, u32 kind, u32 flags, usize at, usize length)
    {
        const auto base = 64 + i * 56;
        put(base, kind, 4);
        put(base + 4, flags, 4);
        put(base + 8, at, 8);
        put(base + 16, at, 8);
        put(base + 32, length, 8);
        put(base + 40, length, 8);
        put(base + 48, 1, 8);
    };
    header(2, 2, 4, 416, 16);
    header(3, 0x6474e551, 6, 0, 0);
    put(56, 4, 2);
    // Two adjacent RX ranges in the interpreter must coalesce.
    put(124, 5, 4);
    interpreter = elf;
    put(124, 6, 4);
    header(4, 6, 4, 64, 6 * 56);
    header(5, 3, 4, 400, 4);
    std::memcpy(elf.data() + 400, "/ld", 4);
    put(56, 6, 2);
    put(7, 0, 1);
    main_file = elf;
    elf = {};
    make_elf();
    CHECK(kernel.vfs().create_readonly_file("/pie", main_file, 0755));
    CHECK(kernel.vfs().create_readonly_file("/ld", interpreter, 0755));
    native::linked_archive = interpreter;
    native::Arguments args;
    auto dynamic = native::load(kernel, "/pie", args);
    EXPECT(dynamic);
    const auto& image = dynamic.value();
    EXPECT(image.personality == native::Personality::linux);
    const auto* entry = image.pages.view().find(image.frame.pc);
    const auto* stack = image.pages.view().find(image.frame.sp);
    EXPECT(entry && entry->image == interpreter.data() && entry->flags == 5 && entry->physical_address);
    EXPECT(stack && stack->physical_address && stack->flags == 3);
    EXPECT(dynamic.value().retire());
    auto standalone = native::load(kernel, "/ld", args);
    EXPECT(standalone && standalone.value().personality == native::Personality::linux);
    EXPECT(standalone.value().frame.pc == hw::layout_base + 0x02000000 + 448);
    EXPECT(standalone.value().retire());
    native::linked_archive = {};
}
#endif

void thread_cost(Kernel& kernel)
{
    const auto group = create(kernel);
    auto& r = process(kernel, group.pid).resources();
    constexpr auto page = hw::page_size;
    constexpr usize size = 36 * page;
    const auto charges = native::page_pool.charged();
    const auto stack = native::native_mmap(r, 0, size, 0, 0x22, ~uptr{0}, 0);
    EXPECT(stack);
    native::process_cost = {};
    const auto allocations = native::page_pool.allocations();
    EXPECT(native::native_mprotect(r, stack.value() + 2 * page, size - 2 * page, 3));
    const usize protection_runs = native::page_pool.allocations() - allocations;
    EXPECT(!r.memory.allows_user_access(stack.value(), 1, memory::page_write));
    EXPECT(r.memory.allows_user_access(stack.value() + 2 * page, size - 2 * page, memory::page_write));
    EXPECT(native::resolve_user_access(r.native_space, stack.value() + size - 2 * page, 1, true, nullptr));
    const auto words = native::entry_stacks.guard_words;
    const auto before = native::entry_stacks.full_checks;
    auto result = kernel.scheduler().create_thread_prepared(
        group.pid,
        process(kernel, group.pid).leader().context,
        [](auto& created) { return native::prepare_native_thread(created); }
    );
    EXPECT(result);
    const auto prepared = native::entry_stacks.full_checks;
    auto& created = thread(kernel, group.pid, result.value());
    const auto lease = created.entry_stack;
    EXPECT(native::retire_native_thread(created));
    const auto retired = native::entry_stacks.full_checks;
    std::printf("cost model=thread prepare_checks=%zu retire_checks=%zu\n", prepared - before, retired - prepared);
    EXPECT(prepared - before == 1 && retired - prepared == 1);
    EXPECT(native::entry_stacks.guard_words - words == 32);
    EXPECT(!native::entry_stacks.validate_inactive(lease, {group.pid, result.value()}));
    EXPECT(native::native_munmap(r, stack.value(), size));
    EXPECT(native::page_pool.charged() == charges);
    const auto& cost = native::process_cost;
    std::printf(
        "cost model=thread_stack protect_allocations=%zu area_pages=%zu owners=%zu retirement=%zu "
        "owner_batches=%zu released_batches=%zu\n",
        protection_runs,
        cost.areas,
        cost.owners,
        cost.retirement,
        cost.owner_batches,
        cost.release_batches
    );
    EXPECT(!protection_runs && !cost.map_rebuilds && !cost.areas && !cost.owners && !cost.retirement);
    EXPECT(cost.owner_batches == 1 && cost.checked_frames == 1 && cost.release_batches == 1);
    retire(kernel, group.pid);
}

void lifecycle_cost(Kernel& kernel, bool dynamic)
{
    std::memcpy(mock::memory.data() + (path_address - hw::user_begin), dynamic ? "/pie" : "/image", dynamic ? 5 : 7);
    const auto group = create(kernel);
    auto& parent = process(kernel, group.pid);
    constexpr usize old_pages = 18;
    const usize new_pages = dynamic ? 20 : old_pages;
    constexpr bool cow = native::copy_on_write_fork;
    auto measure = [&](const char* operation, sched::ProcessId pid, u64 number, uptr arg)
    {
        sched::lookup_counts = {};
        native::process_cost = {};
        bool complete{};
        const auto generation = mock::space_generation;
        const auto result = call(kernel, pid, pid, number, arg, complete);
        EXPECT(mock::space_generation - generation == (number == OK_SYS_EXIT_GROUP ? 0u : 1u));
        auto c = native::process_cost;
        auto f = sched::lookup_counts;
        std::printf(
            "cost model=%s image=%s op=%s slots=%zu leaves=%zu owners=%zu area_pages=%zu "
            "alias_checks=%zu retirement=%zu zero_bytes=%zu image_bytes=%zu protect=%zu protected=%zu "
            "owner_batches=%zu checked_frames=%zu release_batches=%zu fork_batches=%zu\n",
            cow ? "cow" : "eager",
            dynamic ? "dynamic" : "static",
            operation,
            f.slots,
            f.leaves,
            c.owners,
            c.areas,
            c.aliases,
            c.retirement,
            c.zero_bytes,
            c.image_bytes,
            c.protects,
            c.protected_pages,
            c.owner_batches,
            c.checked_frames,
            c.release_batches,
            c.fork_batches
        );
        const bool fork = number == OK_SYS_FORK;
        const bool exec = number == OK_SYS_EXECVE;
        EXPECT(complete == fork);
        EXPECT(!exec || c.lookups <= (dynamic ? 2u : 1u));
        EXPECT(!f.leaves && f.slots <= (fork ? 6u : exec ? 0u : 9u));
        EXPECT(!c.areas && !c.aliases);
        constexpr usize cold = 15;
        EXPECT(c.owners == (fork && !cow ? old_pages - cold : 0));
        EXPECT(c.owner_batches == (fork ? 0u : exec ? 4u : 2u));
        EXPECT(c.checked_frames == (fork ? 0 : exec ? old_pages + new_pages - 2 * cold : new_pages - cold));
        EXPECT(c.release_batches == (fork ? 0u : 2u));
        EXPECT(c.fork_batches == (fork && cow ? 2u : 0u));
        EXPECT(!c.retirement);
        EXPECT(c.zero_bytes == (exec ? hw::page_size : 0));
        EXPECT(c.image_bytes == (exec ? (dynamic ? 1056u : 528u) : 0));
        EXPECT(c.protects == (fork && cow ? 1u : 0u));
        EXPECT(c.protected_pages == (fork && cow ? 2u : 0u));
        return result;
    };
    const auto child = measure("fork", group.pid, OK_SYS_FORK, 0);
    EXPECT(child > 0);
    auto& p = process(kernel, child);
    const auto verify = [&](usize count)
    {
        const auto& r = p.resources();
        EXPECT(r.native_pages.size() == count);
        sched::MemoryMap expected{&native::page_pool};
        EXPECT(native::page_memory_map(r.native_pages, expected));
        EXPECT(r.memory.area_count() == expected.area_count());
        for (usize i = 0; i < expected.area_count(); ++i)
        {
            const auto& a = *r.memory.area(i);
            const auto& b = *expected.area(i);
            EXPECT(a.base == b.base && a.length == b.length && a.permissions == b.permissions);
        }
    };
    verify(old_pages);
    for (usize i = 0; i < old_pages; ++i)
    {
        const auto& before = parent.resources().native_pages[i];
        const auto& after = p.resources().native_pages[i];
        if (before.deferred)
        {
            EXPECT(before.reservation() && after.reservation() && before.deferred == after.deferred);
            continue;
        }
        EXPECT((before.physical_address == after.physical_address) == cow);
        EXPECT(before.copy_on_write == (cow && i != 0) && before.copy_on_write == after.copy_on_write);
        EXPECT(!std::memcmp(
            reinterpret_cast<void*>(before.physical_address),
            reinterpret_cast<void*>(after.physical_address),
            hw::page_size
        ));
    }
    EXPECT(measure("exec", child, OK_SYS_EXECVE, path_address) == 0);
    verify(new_pages);
    EXPECT(p.resources().personality == (dynamic ? sched::UserPersonality::linux : sched::UserPersonality::native));
    if (dynamic)
    {
#if defined(OK_NATIVE_EXIT_REPORTS) || defined(OK_ENABLE_TEST_POINTS)
        EXPECT(console::view().contains("OK_NATIVE_IMAGE personality=linux"));
        EXPECT(console::view().contains("pages=20 physical_first="));
#else
        EXPECT(!console::view().contains("OK_NATIVE_IMAGE"));
#endif
    }
    EXPECT(measure("exit", child, OK_SYS_EXIT_GROUP, 0) == 0);
    EXPECT(kernel.posix().wait(group.pid, child));
    retire(kernel, group.pid);
}

void repeated_fork(Kernel& kernel, usize count)
{
    const auto group = create(kernel);
    auto& r = process(kernel, group.pid).resources();
    auto dirty = native::native_mmap(r, 0, count * hw::page_size, 3, 0x22 | posix::map_POPULATE, ~uptr{0}, 0);
    EXPECT(dirty);
    for (usize i = 0; i < count; ++i)
    {
        const auto* page = r.native_pages.view().find(dirty.value() + i * hw::page_size);
        EXPECT(page && page->flags == 3);
        *reinterpret_cast<usize*>(page->physical_address) = i + 1;
    }
    const auto charged = native::page_pool.charged();
    for (usize round = 0; round < 2; ++round)
    {
        native::process_cost = {};
        bool complete{};
        const auto child = call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete);
        EXPECT(child > 0 && complete);
        const auto& copy = process(kernel, child).resources().native_pages;
        constexpr bool cow = native::copy_on_write_fork;
        const auto& cost = native::process_cost;
        EXPECT(cost.protects == (cow && !round ? 1u : 0u));
        if (cow && !round && count == 16)
        {
            EXPECT(cost.protected_pages == count + 2);
        }
        for (usize i = 0; i < copy.size(); ++i)
        {
            const auto& parent = r.native_pages[i];
            if (parent.reservation())
            {
                EXPECT(copy[i].reservation());
                continue;
            }
            EXPECT((copy[i].physical_address == parent.physical_address) == cow);
            EXPECT(copy[i].flags == parent.flags && parent.copy_on_write == (cow && i != 0));
            if (parent.virtual_address - dirty.value() < count * hw::page_size)
            {
                EXPECT(
                    *reinterpret_cast<usize*>(copy[i].physical_address)
                    == (parent.virtual_address - dirty.value()) / hw::page_size + 1
                );
            }
        }
        EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
        EXPECT(kernel.posix().wait(group.pid, child) && native::page_pool.charged() == charged);
    }
    retire(kernel, group.pid);
}

void borrowed_space(Kernel& kernel, bool replace)
{
    const auto group = create(kernel);
    auto& parent = process(kernel, group.pid).resources();
    const auto generation = mock::space_generation;
    const auto charged = native::page_pool.reserved_count();
    const auto root = parent.native_space.root;
    native::process_cost = {};
    bool complete{};
    const auto child = user::linux_bootstrap::linux_vfork<native::lu::configured_native_profile()>(
        kernel,
        group.pid,
        replace ? hw::user_end - 512 : 0,
        [&] { return call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete); }
    );
    EXPECT(child > 0 && complete && kernel.scheduler().frozen(group.pid));
    auto& borrower = process(kernel, child).resources();
    EXPECT(borrower.native_pages.empty() && !borrower.memory.area_count());
    EXPECT(&borrower.vm() == &parent && borrower.native_space.root == root);
    const auto limit = borrower.limits.address_space.current;
    borrower.limits.address_space.current = parent.native_pages.size() * hw::page_size;
    EXPECT(
        native::native_mmap(borrower, 0, hw::page_size, 3, 0x22, ~uptr{0}, 0).status().code() == StatusCode::no_memory
    );
    borrower.limits.address_space.current = limit;
    EXPECT(mock::space_generation == generation && native::page_pool.reserved_count() == charged);
    EXPECT(!native::process_cost.fork_batches && !native::process_cost.protects);
    const auto source = kernel_proc_source(kernel);
    fs::ProcProcess before, after;
    EXPECT(source.process(source.context, child, before));
    EXPECT(before.virtual_pages == parent.native_pages.size() && before.resident_pages < before.virtual_pages);
    const auto address = parent.native_pages[2].virtual_address;
    EXPECT(native::resolve_user_access(borrower.native_space, address, 4, true, nullptr));
    EXPECT(parent.native_pages[2].physical_address && !parent.native_pages[2].deferred);
    EXPECT(source.process(source.context, child, after));
    EXPECT(after.virtual_pages == before.virtual_pages && after.resident_pages == before.resident_pages + 1);
    // Model the second hold observing a different generation of the lender.
    ++borrower.native_space.generation;
    EXPECT(source.process(source.context, child, after));
    EXPECT(after.pid == static_cast<u64>(child) && !after.virtual_pages && !after.resident_pages);
    borrower.native_space = parent.native_space;
    if (replace)
    {
        auto* path = mock::memory.data() + (path_address - hw::user_begin);
        const auto initial = path[1];
        path[1] = std::byte{'?'};
        EXPECT(exec(kernel, child, child, complete) < 0 && complete);
        EXPECT(kernel.scheduler().frozen(group.pid) && borrower.native_space.root == root);
        path[1] = initial;
        EXPECT(exec(kernel, child, child, complete) == 0 && !complete);
        EXPECT(!kernel.scheduler().frozen(group.pid) && !borrower.vfork_memory && borrower.native_space.root != root);
    }
    EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
    EXPECT(!kernel.scheduler().frozen(group.pid) && parent.native_space.root == root);
    EXPECT(kernel.posix().wait(group.pid, child));
    retire(kernel, group.pid);
}

void busy_vfork(Kernel& kernel, bool replace)
{
    const auto group = create(kernel);
    auto& scheduler = kernel.scheduler();
    auto& parent = process(kernel, group.pid);
    auto& caller = parent.leader();
    run_elsewhere(kernel, group.pid, group.sibling);
    OtherCpu cpu{kernel, group.pid, group.sibling};
    bool complete{};
    constexpr uptr stack = hw::user_end - 512;
    const auto child = user::linux_bootstrap::linux_vfork<lu::configured_native_profile()>(
        kernel,
        group.pid,
        stack,
        [&] { return call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete); }
    );
    EXPECT(child > 0 && complete && !scheduler.frozen(group.pid));
    auto& copy = process(kernel, child);
    auto& vm = copy.resources();
    EXPECT(!vm.vfork_memory && vm.native_space.root != parent.resources().native_space.root);
    EXPECT(vm.memory.area_count() == parent.resources().memory.area_count() && vm.memory.area_count());
    EXPECT(vm.native_pages.size() == parent.resources().native_pages.size());
    EXPECT(vm.native_pages[1].copy_on_write == native::copy_on_write_fork);
    EXPECT(copy.leader().native_frame.sp == stack && caller.vfork_child == static_cast<u64>(child));
    scheduler.put_prev(0);
    EXPECT(caller.queued_cpu == sched::no_cpu && !scheduler.activate_thread(group.pid, group.pid));
    EXPECT(scheduler.current_tid(other_cpu) == group.sibling);
    if (replace)
    {
        auto* path = mock::memory.data() + (path_address - hw::user_begin);
        const auto saved = path[1];
        path[1] = std::byte{'?'};
        EXPECT(exec(kernel, child, child, complete) < 0 && complete && caller.queued_cpu == sched::no_cpu);
        path[1] = saved;
        EXPECT(exec(kernel, child, child, complete) == 0 && !complete);
        EXPECT(!caller.vfork_child && caller.queued_cpu != sched::no_cpu);
    }
    EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
    EXPECT(!caller.vfork_child && caller.queued_cpu != sched::no_cpu);
    EXPECT(scheduler.current_tid(other_cpu) == group.sibling);
    cpu.join();
    EXPECT(!cpu.frozen_seen() && kernel.posix().wait(group.pid, child));
    retire(kernel, group.pid);
}

#ifdef OK_ARCH_TARGET_X86_64
void vfork_shared_retry(Kernel& kernel, bool stop)
{
    const auto group = create(kernel);
    auto& parent = process(kernel, group.pid);
    auto& vm = parent.resources();
    auto area = native::native_mmap(vm, 0, hw::page_size, 3, posix::map_ANONYMOUS | posix::map_SHARED, ~uptr{0}, 0);
    EXPECT(area);
    const auto reserved = native::page_pool.reserved_count();
    const auto resident = native::page_pool.user_count();
    run_elsewhere(kernel, group.pid, group.sibling);
    std::optional<OtherCpu> cpu;
    if (stop)
    {
        cpu.emplace(
            kernel,
            group.pid,
            group.sibling,
            false,
            [](Kernel& k, sched::ProcessId pid)
            {
                const native::SignalHold hold;
                CHECK(k.scheduler().stop_process(pid, OK_SIGSTOP));
            }
        );
    }
    else
    {
        native::process_cost.after_snapshot = [](sched::ProcessResources&) { mock::after_sample_ns = 100'000'000; };
    }
    constexpr uptr tid_address = hw::user_begin + 1024;
    constexpr uptr pidfd_address = tid_address + 4;
    user::linux_bootstrap::fork_attributes[smp::current_cpu()] =
        {.child_tid = tid_address, .set_tid = true, .clear_tid = true, .pidfd_address = pidfd_address, .pidfd = true};
    i32 fd = -1;
    auto* output = mock::memory.data() + (pidfd_address - hw::user_begin);
    std::memcpy(output, &fd, sizeof(fd));
    bool complete{};
    constexpr uptr stack = hw::user_end - 512;
    const auto child = user::linux_bootstrap::linux_vfork<lu::configured_native_profile()>(
        kernel,
        group.pid,
        stack,
        [&] { return call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete); }
    );
    native::process_cost = {};
    std::memcpy(&fd, output, sizeof(fd));
    auto& scheduler = kernel.scheduler();
    const auto* page = vm.native_pages.view().find(area.value());
    if (stop)
    {
        cpu->join();
        EXPECT(cpu->frozen_seen() && parent.job_control().stopped);
        EXPECT(!child && !complete && !scheduler.frozen(group.pid) && fd == -1);
        EXPECT(parent.children().empty() && !parent.leader().vfork_child && page->reservation());
        EXPECT(native::page_pool.reserved_count() == reserved && native::page_pool.user_count() == resident);
        scheduler.put_prev(0);
        EXPECT(scheduler.continue_process(group.pid));
    }
    else
    {
        EXPECT(child > 0 && complete && !scheduler.frozen(group.pid));
        auto& copy = process(kernel, child);
        EXPECT(!copy.resources().vfork_memory && copy.leader().native_frame.sp == stack);
        EXPECT(copy.leader().tls.set_tid_address == tid_address && copy.leader().tls.clear_tid_address == tid_address);
        EXPECT(fd >= 3);
        auto* slot = parent.fd_table().entry(fd);
        EXPECT(slot && slot->used && slot->close_on_exec && slot->open->pid_target == static_cast<u64>(child));
        auto* inherited = copy.fd_table().entry(fd);
        EXPECT(!inherited || !inherited->used);
        EXPECT(kernel.posix().close(fd));
        EXPECT(!page->reservation() && native::page_pool.is_shared(page->physical_address));
        EXPECT(copy.resources().native_pages.view().find(area.value())->physical_address == page->physical_address);
        EXPECT(scheduler.current_tid(other_cpu) == group.sibling);
        scheduler.put_prev(0);
        EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
        EXPECT(kernel.posix().wait(group.pid, child) && !parent.leader().vfork_child);
        OtherCpu sibling{kernel, group.pid, group.sibling};
        sibling.join();
    }
    retire(kernel, group.pid);
}

void vfork_pressure(Kernel& kernel, bool shared)
{
    const auto group = create(kernel);
    auto& parent = process(kernel, group.pid).resources();
    const auto flags = posix::map_ANONYMOUS | (shared ? posix::map_SHARED : posix::map_PRIVATE);
    const usize size = (shared ? 8 : 32) * 1024 * 1024;
    auto area = native::native_mmap(parent, 0, size, 3, flags, ~uptr{0}, 0);
    EXPECT(area);
    const auto reserved = native::page_pool.reserved_count();
    const auto resident = native::page_pool.user_count();
    run_elsewhere(kernel, group.pid, group.sibling);
    bool complete{};
    constexpr uptr stack = hw::user_end - 512;
    const auto spawn = [&]
    {
        return user::linux_bootstrap::linux_vfork<lu::configured_native_profile()>(
            kernel,
            group.pid,
            stack,
            [&] { return call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete); }
        );
    };
    if (!shared)
    {
        // A duplicate promise cannot fit, even after a freeze timeout.
        native::process_cost.after_snapshot = [](sched::ProcessResources&) { mock::after_sample_ns = 100'000'000; };
        EXPECT(spawn() < 0 && complete && !kernel.scheduler().frozen(group.pid));
        native::process_cost = {};
        EXPECT(native::page_pool.reserved_count() == reserved && native::page_pool.user_count() == resident);
        kernel.scheduler().put_prev(0);
    }
    OtherCpu cpu{kernel, group.pid, group.sibling};
    const auto child = spawn();
    EXPECT(child > 0 && complete && kernel.scheduler().frozen(group.pid));
    cpu.join();
    EXPECT(cpu.frozen_seen() && &process(kernel, child).resources().vm() == &parent);
    EXPECT(process(kernel, child).leader().native_frame.sp == stack);
    EXPECT(native::page_pool.reserved_count() == reserved && native::page_pool.user_count() == resident);
    EXPECT(parent.native_pages.view().find(area.value())->reservation());
    kernel.scheduler().put_prev(0);
    EXPECT(exec(kernel, child, child, complete) == 0 && !complete);
    EXPECT(!kernel.scheduler().frozen(group.pid));
    EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
    EXPECT(kernel.posix().wait(group.pid, child));
    retire(kernel, group.pid);
}

// The provider cannot return its clean pages until the VM drops mm.
void cache_pressure(Kernel& kernel, bool fault)
{
    const auto group = create(kernel);
    auto& vm = process(kernel, group.pid).resources();
    bool complete{};
    const auto child = fault ? call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete) : 0;
    EXPECT(!fault || (child > 0 && vm.native_pages[1].copy_on_write));
    auto& frames = kernel.memory().frames();
    memory::ChargeAccount pages;
    bool busy = true;
    fs::FilePageCache cache;
    CHECK(cache.bind(kernel.memory(), pages, &busy));
    for (usize i = 0; i < 8; ++i)
    {
        CHECK(cache.obtain(i));
    }
    static std::array<memory::PhysicalFrame, 16384> held;
    usize count{};
    while (frames.free_frames() > native::page_pool.reserved_count())
    {
        auto frame = frames.allocate();
        CHECK(frame && count < held.size());
        held[count++] = frame.value();
    }

    struct Pressure : memory::FrameAllocator::Cache
    {
        std::atomic<bool> seen{};
    } pressure;

    pressure.evict = [](memory::FrameAllocator::Cache& cache) -> usize
    {
        static_cast<Pressure&>(cache).seen.store(true, std::memory_order_release);
        return 0;
    };
    frames.register_cache(pressure);
    std::thread provider(
        [&]
        {
            const smp::ScopedHostedCpu cpu{other_cpu};
            while (!pressure.seen.load(std::memory_order_acquire))
            {
                std::this_thread::yield();
            }
            const sched::AddressSpaceGate::Hold hold(vm.mm);
            frames.set_cache_busy(busy, false);
        }
    );
    hw::Trap trap{hw::TrapKind::page_fault};
    trap.fault_address = vm.native_pages[1].virtual_address;
    const auto old = vm.native_pages[1].physical_address;
    const auto ok = fault ? native::resolve_user_fault(vm, trap, vm.mm.translation_sequence.load())
                          : native::native_mmap(vm, 0, hw::page_size, 3, 0x22, ~uptr{0}, 0).ok();
    const bool requested = pressure.seen.exchange(true);
    provider.join();
    frames.unregister_cache(pressure);
    EXPECT(ok && requested && !pages.used());
    while (count)
    {
        CHECK(frames.release(held[--count]));
    }
    CHECK(cache.clear());
    if (fault)
    {
        EXPECT(!vm.native_pages[1].copy_on_write && vm.native_pages[1].physical_address != old);
        EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
        EXPECT(kernel.posix().wait(group.pid, child));
    }
    retire(kernel, group.pid);
}
#endif

void cached_text(Kernel& kernel)
{
    constexpr usize text_pages = 24;
    constexpr usize bytes = text_pages * hw::page_size;
    put(64 + 32, bytes, 8);
    put(64 + 40, bytes, 8);
    put(120 + 8, bytes, 8);
    put(120 + 16, hw::user_begin + bytes, 8);
    put(120 + 24, hw::user_begin + bytes, 8);
    native::linked_archive = elf;
    native::process_cost = {};
    const auto first = create(kernel), second = create(kernel);
    auto& a = process(kernel, first.pid).resources();
    auto& b = process(kernel, second.pid).resources();
    constexpr usize private_data = 2 * 16;
    for (auto* r : {&a, &b})
    {
        EXPECT(r->native_pages[0].flags == 5 && r->native_pages[1].reservation());
        EXPECT(native::resolve_shm_fault(*r, hw::user_begin + 256) == native::ModuleFaultResult::none);
        const auto* top = r->native_pages.view().find(r->stack_end - 1);
        EXPECT(top && top->physical_address && top->flags == 3);
    }
    const auto frame = a.native_pages[0].physical_address;
    EXPECT(frame && frame == b.native_pages[0].physical_address && native::page_pool.reference_count(frame) == 2);
    EXPECT(!std::memcmp(reinterpret_cast<void*>(frame), elf.data(), hw::page_size));
    EXPECT(native::process_cost.image_bytes == private_data + hw::page_size);

    const auto fault = [](sched::ProcessResources& r, usize i)
    { return native::resolve_shm_fault(r, hw::user_begin + i * hw::page_size); };
    EXPECT(!native::prepare_image_range(a.native_pages, hw::user_begin + hw::page_size, 1));
    EXPECT(a.native_pages[1].reservation());
    const auto cold_before = native::page_pool.reserved_count();
    EXPECT(fault(a, 3) == native::ModuleFaultResult::resolved);
    const auto cold = cold_before - native::page_pool.reserved_count();
    EXPECT(cold == 4);
    EXPECT(a.native_pages[2].reservation() && a.native_pages[6].flags == 5 && a.native_pages[7].reservation());
    EXPECT(native::process_cost.image_bytes == private_data + 5 * hw::page_size);
    // Roll back two misses and four retained neighbours together.
    const auto charged = native::page_pool.reserved_count();
    const auto users = native::page_pool.user_count();
    mock::fail_update = true;
    EXPECT(fault(b, 1) == native::ModuleFaultResult::segmentation);
    mock::fail_update = false;
    EXPECT(native::page_pool.reserved_count() == charged && native::page_pool.user_count() == users);
    for (usize i = 1; i <= 6; ++i)
    {
        EXPECT(b.native_pages[i].reservation() && !b.native_pages.frame(i)->generation);
        if (i >= 3)
        {
            EXPECT(native::page_pool.reference_count(a.native_pages[i].physical_address) == 1);
        }
    }
    EXPECT(fault(a, 1) == native::ModuleFaultResult::resolved);
    for (usize i = 7; i < text_pages; i += 4)
    {
        EXPECT(fault(a, i) == native::ModuleFaultResult::resolved);
    }
    const auto reads = native::process_cost.image_bytes;
    const auto generation = b.mm.translation_sequence.load();
    const auto warm_before = native::page_pool.reserved_count();
    native::process_cost.image_batches = native::process_cost.image_hits = 0;
    EXPECT(fault(b, 9) == native::ModuleFaultResult::resolved);
    const auto warm = warm_before - native::page_pool.reserved_count();
    const usize updates = b.mm.translation_sequence.load() - generation;
    EXPECT(warm == 16 && updates == 1);
    EXPECT(native::process_cost.image_batches == 1 && native::process_cost.image_hits == 16);
    for (usize i = 1; i <= 16; ++i)
    {
        EXPECT(b.native_pages[i].physical_address == a.native_pages[i].physical_address);
        EXPECT(
            b.native_pages[i].flags == 5 && native::page_pool.reference_count(b.native_pages[i].physical_address) == 2
        );
    }
    EXPECT(b.native_pages[17].reservation() && native::process_cost.image_bytes == reads);
    std::printf(
        "cost model=text cold_pages=%zu warm_pages=%zu warm_bytes=%zu updates=%zu\n",
        cold,
        warm,
        native::process_cost.image_bytes - reads,
        updates
    );
    EXPECT(native::native_mprotect(b, hw::user_begin + 19 * hw::page_size, hw::page_size, 0));
    EXPECT(fault(b, 17) == native::ModuleFaultResult::resolved);
    EXPECT(b.native_pages[18].flags == 5 && b.native_pages[19].reservation() && b.native_pages[20].reservation());
    EXPECT(native::process_cost.image_bytes == reads);
    auto* node = kernel.vfs().lookup("/image");
    CHECK(node);
    const auto alias =
        native::native_mmap(a, 0, hw::page_size, 1, posix::map_PRIVATE, 4, 0, node, elf.size(), {}, false, elf);
    EXPECT(alias && native::resolve_user_access(a.native_space, alias.value(), 1, false, nullptr));
    EXPECT(a.native_pages.view().find(alias.value())->physical_address == frame);
    EXPECT(native::native_munmap(a, alias.value(), hw::page_size));
    EXPECT(!native::native_mprotect(a, hw::user_begin, hw::page_size, 7));
    EXPECT(native::native_mprotect(a, hw::user_begin, hw::page_size, 3));
    EXPECT(a.native_pages[0].flags == 1 && a.native_pages[0].copy_on_write);
    EXPECT(native::resolve_user_access(a.native_space, hw::user_begin, 1, true, nullptr));
    EXPECT(!a.native_pages[0].image && a.native_pages[0].physical_address != frame);
    *reinterpret_cast<std::byte*>(a.native_pages[0].physical_address) = {};
    EXPECT(native::page_pool.reference_count(frame) == 1 && *reinterpret_cast<std::byte*>(frame) == elf[0]);
    EXPECT(native::native_mprotect(b, hw::user_begin, hw::page_size, 3));
    EXPECT(native::resolve_user_access(b.native_space, hw::user_begin, 1, true, nullptr));
    EXPECT(!b.native_pages[0].image && b.native_pages[0].physical_address != frame);
    retire(kernel, first.pid);
    retire(kernel, second.pid);
#ifdef OK_ARCH_TARGET_X86_64
    // A static Linux template straddles two otherwise cold text pages.
    put(7, 3, 1);
    put(56, 3, 2);
    put(176, 7, 4);
    put(180, 4, 4);
    constexpr usize tls = 4 * hw::page_size - 8;
    put(184, tls, 8);
    put(192, hw::user_begin + tls, 8);
    put(208, 16, 8);
    put(216, 3 * hw::page_size, 8);
    put(224, 8, 8);
    const auto linux_image = create(kernel);
    const auto& loaded = process(kernel, linux_image.pid).resources().native_pages;
    EXPECT(loaded[0].flags == 5 && loaded[1].reservation());
    EXPECT(loaded[3].flags == 5 && loaded[4].flags == 5 && loaded[5].reservation());
    retire(kernel, linux_image.pid);
    put(7, 0, 1);
#endif
    make_elf();
    elf[512] = std::byte{0xa5};
    const auto partial = create(kernel);
    auto& r = process(kernel, partial.pid).resources();
    EXPECT(r.native_pages[0].flags == 5 && r.native_pages[0].image_size == 512);
    EXPECT(native::resolve_shm_fault(r, hw::user_begin) == native::ModuleFaultResult::none);
    const auto* data = reinterpret_cast<const std::byte*>(r.native_pages[0].physical_address);
    EXPECT(!std::memcmp(data, elf.data(), 512) && data[512] == std::byte{});
    retire(kernel, partial.pid);
    elf[512] = {};
    native::linked_archive = {};
}

// A sibling changes the map after the scheduler snapshot but before the page copy.
void changed_snapshot(Kernel& kernel)
{
    const auto group = create(kernel);
    auto& parent = process(kernel, group.pid).resources();
    constexpr i32 high = sched::max_process_fds - 1;
    EXPECT(kernel.posix().activate(group.pid));
    EXPECT(kernel.posix().duplicate_to(1, high, posix::o_CLOEXEC));
    native::process_cost.after_snapshot = [](sched::ProcessResources& r)
    { CHECK(native::native_mmap(r, 0, hw::page_size, 3, posix::map_SHARED | posix::map_ANONYMOUS, ~uptr{0}, 0)); };
    bool complete{};
    const auto child = call(kernel, group.pid, group.pid, OK_SYS_FORK, 0, complete);
    native::process_cost = {};
    EXPECT(child > 0 && complete);
    auto& copy = process(kernel, child).resources();
    EXPECT(copy.files.contains(high));
    EXPECT(copy.memory.area_count() == parent.memory.area_count());
    const auto& shared = parent.native_pages[2];
    EXPECT(native::page_pool.is_shared(shared.physical_address));
    EXPECT(copy.native_pages[2].physical_address == shared.physical_address);
    EXPECT(
        copy.memory.allows_user_access(shared.virtual_address, hw::page_size, memory::page_write | memory::page_shared)
    );
    EXPECT(!copy.native_pages[2].copy_on_write);
    EXPECT(exec(kernel, child, child, complete) == 0 && !complete);
    EXPECT(!copy.files.contains(high) && parent.files.contains(high));
    EXPECT(native::page_pool.reference_count(shared.physical_address) == 1);
    EXPECT(call(kernel, child, child, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
    EXPECT(kernel.posix().wait(group.pid, child));
    retire(kernel, group.pid);
}
} // namespace

int main()
{
    static Kernel kernel;
#ifdef OK_ARCH_TARGET_X86_64
    alignas(4096) static std::array<std::byte, 64 * 1024 * 1024> ram;
    static memory::PhysicalMemoryMap map;
    CHECK(
        map.add({reinterpret_cast<uptr>(ram.data()), ram.size(), memory::RegionType::usable}, memory::MapSource::fdt)
    );
    CHECK(map.normalize(hw::page_size) && kernel.boot({.physical_memory = &map}));
    auto& frames = kernel.memory().frames();
    const auto free = frames.free_frames();
    const auto reserve = free / 16;
    CHECK(
        reserve >= 256
        && native::page_pool
               .activate(frames, native::NativePagePool::Source::qualified_firmware, reserve, free - reserve, true)
    );
#else
    CHECK(kernel.boot({}));
#endif
    CHECK(kernel.posix().activate(0));
    CHECK(native::entry_stacks.activate(native::entry_stack_arena));
    CHECK(kernel.scheduler().configure_cpus(2) && kernel.scheduler().set_online_cpus(0x3));
    native::runtime_kernel = &kernel;
    native::started = true;
    mock::spaces_enabled = true;
    // The runtime's frozen check (installed when it starts serving threads).
    smp::bkl_frozen_check = native::group_frozen;
    make_elf();
#ifdef OK_ARCH_TARGET_X86_64
    dynamic_files(kernel);
#endif
    CHECK(kernel.vfs().create_readonly_file("/image", elf, 0755));
#ifdef OK_ARCH_TARGET_X86_64
    lifecycle_cost(kernel, true);
#endif
    thread_cost(kernel);
    lifecycle_cost(kernel, false);
    repeated_fork(kernel, 16);
    repeated_fork(kernel, 40);
    borrowed_space(kernel, false);
    borrowed_space(kernel, true);
#ifdef OK_ARCH_TARGET_X86_64
    vfork_shared_retry(kernel, false);
    vfork_shared_retry(kernel, true);
    vfork_pressure(kernel, false);
    vfork_pressure(kernel, true);
    cache_pressure(kernel, false);
    if (native::copy_on_write_fork)
    {
        cache_pressure(kernel, true);
    }
    std::array<Group, 8> groups{};
    for (auto& group : groups)
    {
        group = create(kernel);
        auto& resources = process(kernel, group.pid).resources();
        EXPECT(native::native_mmap(resources, 0, 4 * 1024 * 1024, 3, 0x22, ~uptr{0}, 0));
    }
    std::printf(
        "cost model=64MiB groups=%zu managed=%zu activation=%zu reserve=%zu user=%zu promised=%zu objects=%zu "
        "free=%zu\n",
        groups.size(),
        frames.total_frames(),
        free,
        reserve,
        native::page_pool.user_count(),
        native::page_pool.reserved_count(),
        native::page_pool.object_count(),
        frames.free_frames()
    );
#endif
    busy_vfork(kernel, false);
    busy_vfork(kernel, true);
#ifdef OK_ARCH_TARGET_X86_64
    for (auto group : groups)
    {
        retire(kernel, group.pid);
    }
#endif
    cached_text(kernel);
#ifndef OK_NATIVE_EXIT_REPORTS
    // A simulated entry refusal still triggers the next process exit report.
    for (bool rejected : {false, true})
    {
        const auto group = create(kernel);
        if (rejected)
        {
            native::count_entry(&native::EntryCpu::rejections);
        }
        bool complete{};
        EXPECT(call(kernel, group.pid, group.pid, OK_SYS_EXIT_GROUP, 0, complete) == 0 && !complete);
        EXPECT(console::view().contains("OK_ENTRY_STACKS") == rejected);
        EXPECT(console::view().contains("rejected=1 ") == rejected);
        EXPECT(kernel.scheduler().reap_orphans());
    }
#endif
    changed_snapshot(kernel);
    refused_exec_thaws_sibling(kernel);
    exec_quiesces_sibling(kernel);
    exec_quiesces_leader(kernel);
    exec_without_other_cpu(kernel);
    inspect_unpublished_exec(kernel);
    exit_beats_exec(kernel);
    exit_group_quiesces_sibling(kernel);
    breach_after_quiesce_stops(kernel);
    leaseless_leader_exec(kernel);
    exec_drops_leader_hotplug_request(kernel);
    exit_group_after_kill_reports_kill(kernel);
    kernel_claimers_are_distinct(kernel);
    kill_never_waits(kernel);
    exit_group_releases_signal_gate(kernel);
    // The sibling's own step from here on (the runtime's user entry).
    native::shared_capture.set_entry(native::enter_unlocked);
    for (const auto kind : {hw::TrapKind::syscall, hw::TrapKind::timer, hw::TrapKind::page_fault})
    {
        step_frozen_sibling_thaws(kernel, kind);
    }
    step_sibling_erased_by_exec(kernel);
    native::shared_capture.set_entry(nullptr);
    const auto stacks = native::entry_stacks.accounting();
    EXPECT(!stacks.leased_slots && !stacks.active_slots && !stacks.quarantined_slots);
    EXPECT(stacks.reservations == stacks.releases && native::runtime_status().ok());
    EXPECT(smp::check_total(smp::KernelCheck::quiesce_timeouts) == 0);
    // Lock order and the class rule hold across the kernel lock's release
    // inside the dispatcher (OK_LOCK_DEBUG, OK_HOSTED_LOCK_MODEL).
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        EXPECT(smp::lock_violation_count(cpu) == 0);
    }
    EXPECT(smp::check_total(smp::KernelCheck::class_rule) == 0);
    std::printf("PASS native exec eviction checks=%zu scope=hosted-model model_cpus=2 guest=0 smp=0\n", checks);
}
