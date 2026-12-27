#include "ok/smp/bringup.hpp"

#include "../arch/tlb_tags.hpp"
#include "ok/arch/arch.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/execution.hpp"
#include "ok/arch/smp.hpp"
#include "ok/core/kernel.hpp"
#include "ok/core/native_shutdown.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/memory/memory.hpp"
#include "ok/sched/kernel_task_loop.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/hotplug.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/smp/rcu.hpp"

#include <array>

extern "C" void ok_platform_console_write_char(char value) __attribute__((weak));

namespace ok::smp
{
namespace
{

// Each secondary runs its kernel loop, syscalls included, on its own stack.
constexpr usize secondary_stack_pages = 64;
constexpr u64 start_timeout_ns = 2'000'000'000;
constexpr u64 ping_timeout_ns = 500'000'000;

constinit BringupReport report{};
constinit memory::ChargeAccount stack_charges{};
bool attempted{};
// The kernel bring-up served, for the hotplug test's passes.
[[maybe_unused]] Kernel* bringup_kernel{};

void console(std::string_view text)
{
    if (ok_platform_console_write_char == nullptr)
    {
        return;
    }
    for (char value : text)
    {
        ok_platform_console_write_char(value);
    }
}

void console_number(u64 value)
{
    char digits[20];
    usize count = 0;
    do
    {
        digits[count++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (count != 0)
    {
        console({&digits[--count], 1});
    }
}

void emit_report()
{
    console("OK_SMP scope=hardware cpus=");
    console_number(report.discovered);
    console(" online=");
    console_number(report.online);
    console(" ap_start=");
    console(report.method);
    console(" ipi=");
    console(report.ipi);
    if (!report.reason.empty())
    {
        console(" reason=");
        console(report.reason);
    }
    if (const auto tsc = arch::smp::clock_sync_name(); !tsc.empty())
    {
        console(" tsc=");
        console(tsc);
    }
    console("\n");
}

// How user entries treat the TLB on the started CPUs: the narrowest ASID width
// (none: every entry flushes the user TLB) and whether x86 PCIDs carry it.
void emit_tlb_report(u32 online)
{
    const auto tags = arch::execution::tlb_tag_report(online);
    if (!tags.supported)
    {
        return;
    }
    console("OK_SMP_TLB scope=hardware asid=");
    if (tags.asid_bits == 0)
    {
        console("none");
    }
    else
    {
        console_number(tags.asid_bits);
    }
    console(tags.pcid ? " pcid=on\n" : " pcid=off\n");
}

// Spins until `done` holds or `timeout_ns` passed on the boot CPU's clock.
template <typename Done>
bool wait_for(Done done, u64 timeout_ns)
{
    const auto start = arch::monotonic_nanoseconds();
    if (!start)
    {
        return done();
    }
    for (;;)
    {
        rcu_checkpoint();
        if (done())
        {
            return true;
        }
        const auto now = arch::monotonic_nanoseconds();
        if (!now || now.value() - start.value() >= timeout_ns)
        {
            return done();
        }
        arch::ArchOperations::spin_pause();
    }
}

void set_state(CpuId cpu, CpuState state)
{
    cpu_record(cpu).state.store(static_cast<u8>(state), std::memory_order_release);
}

[[nodiscard]] CpuState state_of(CpuId cpu)
{
    return static_cast<CpuState>(cpu_record(cpu).state.load(std::memory_order_acquire));
}

#if defined(OK_ARCH_SMP_START)
constexpr u64 stop_timeout_ns = 2'000'000'000;

// Why the latest stop or restart failed (transition_failure), CPU 0 only.
constinit std::string_view transition_failed{};

[[nodiscard]] Status failed(std::string_view reason, Status status) noexcept
{
    transition_failed = reason;
    return status;
}

// Stops and restarts run one at a time: x86 starts share one trampoline page.
// The turn is a try-only token (hotplug_turn): never waited for and outside
// the lock-debug record, since its holder releases and retakes the kernel
// lock while it waits (wait_unlocked).
class HotplugTurn
{
public:
    HotplugTurn() noexcept
        : owned_(hotplug_turn.try_lock())
    {
    }

    ~HotplugTurn()
    {
        if (owned_)
        {
            hotplug_turn.unlock();
        }
    }

    HotplugTurn(const HotplugTurn&) = delete;
    HotplugTurn& operator=(const HotplugTurn&) = delete;

    explicit operator bool() const noexcept
    {
        return owned_;
    }

private:
    bool owned_;
};

// Set by a leaving CPU that still found a user entry;
// read by its requester once it parked.
constinit std::array<std::atomic<bool>, max_cpus> leave_faults{};

// Waits until `done` holds, for at most `timeout_ns`, serving this CPU's
// interrupts meanwhile (lines routed here, IPIs). A caller that holds the
// kernel lock (the smp_hotplug_test knob, the boot check) releases it for
// the wait and takes it again (rule W0): the CPU waited for may need it.
template <typename Done>
bool wait_unlocked(Done done, u64 timeout_ns)
{
    static_cast<void>(check_class_wait("hotplug wait under a spin lock"));
    const bool held = kernel_lock.owned_by_current_cpu();
    if (held)
    {
        bkl_unlock();
    }
    const bool met = wait_for(
        [&]
        {
            interrupt::serve_local_interrupts();
            return done();
        },
        timeout_ns
    );
    if (held)
    {
        interrupt::lock_kernel_serving_interrupts();
    }
    return met;
}

// Stops and restarts are serialized by the hotplug turn alone (WP7b): the
// kernel lock is not required. They run on CPU 0, which owns the topology
// (Kernel::tick and the hotplug service run there).
[[nodiscard]] Status hotplug_request(CpuId cpu)
{
    if (cpu == 0 || cpu >= max_cpus || cpu == current_cpu())
    {
        return Status::invalid_argument("hotplug acts on a secondary CPU other than the caller");
    }
    if (current_cpu() != 0)
    {
        return Status::denied("hotplug runs on the boot CPU");
    }
    if ((started_mask() & (u32{1} << cpu)) == 0)
    {
        return Status::invalid_argument("hotplug acts on a CPU bring-up started");
    }
    return Status::success();
}

// The CPU leaving, at a loop pass outside user code (stop_secondary_cpu),
// while its requester holds the hotplug turn. It takes no kernel lock
// (WP7b): its runtime hook touches only this CPU's slot and records, and the
// line moves run under the router lock.
[[noreturn]] void leave(CpuId cpu)
{
    auto& record = cpu_record(cpu);
    bool clean = ok_smp_cpu_leaving == nullptr || ok_smp_cpu_leaving(cpu);
    // Out of the online mask first: IPIs and shootdowns stop covering it, and
    // every routable chip refuses it as a target (route() checks the mask
    // under the router lock), so neither bind_platform_irq nor a top half's
    // follow() can place a line here once the lines move away below. A
    // follow() that routed one here before still ran under that lock, ahead
    // of the move.
    detail::online.fetch_and(~(u32{1} << cpu), std::memory_order_seq_cst);
    static_cast<void>(interrupt::retarget_platform_irqs_away(cpu));
    // What reached it before the others saw it leave, then nothing more.
    interrupt::serve_local_interrupts();
    arch::smp::stop_local();
    record.ipi_pending.store(0, std::memory_order_release);
    // No further interrupt service or kernel work after the final report.
    if (!rcu.depart())
    {
        clean = false;
    }
    leave_faults[cpu].store(!clean, std::memory_order_relaxed);
    set_state(cpu, CpuState::offline);
    arch::smp::park_self(cpu);
}
#endif

#if defined(OK_SMP_HOTPLUG_TEST) && defined(OK_ARCH_SMP_START)
// The highest started secondary, the one the test cycles; 0 for none. A plain
// loop: __builtin_clz pulls libgcc's __clzdi2, whose medlow table reference
// does not reach the rv64 kernel's higher-half link address.
CpuId cycled_cpu() noexcept
{
    const u32 secondaries = started_mask() & ~u32{1};
    CpuId cpu = 0;
    for (CpuId bit = 1; bit < max_cpus; ++bit)
    {
        if ((secondaries & (u32{1} << bit)) != 0)
        {
            cpu = bit;
        }
    }
    return cpu;
}

// Online time of the cycled CPU between two cycles.
constexpr u64 hotplug_period_ns = 100'000'000;
constinit HotplugStatistics hotplug_stats{};
constinit std::array<HotplugFailure, 2> hotplug_failures{};
u64 hotplug_next{};
#endif

#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_ARCH_SMP_START)
// How long a parked CPU must stay quiet after an IPI raised at it.
constexpr u64 parked_quiet_ns = 20'000'000;

// Debug test point before userland: CPU 1 leaves, takes no IPI while parked,
// returns, and answers an IPI again.
void boot_hotplug_check(Kernel& kernel)
{
    constexpr CpuId cpu = 1;
    constexpr u32 bit = u32{1} << cpu;
    if ((online_mask() & bit) == 0)
    {
        return;
    }
    const bool stopped = stop_secondary_cpu(kernel, cpu).ok() && (online_mask() & bit) == 0
                         && (kernel.scheduler().online_cpus() & bit) == 0 && state_of(cpu) == CpuState::offline
                         && !rcu.participating(cpu);
    // Parked: send_ipi() skips it, and an IPI raised at its hardware anyway
    // is not taken (x86 halts with interrupts off, aarch64 is off, the rv64
    // park loop only rereads its mailbox). The restart discards what stayed
    // pending (INIT, GicV2::reset_cpu_lines, the park loop's MSIP clear).
    bool quiet = false;
    if (stopped)
    {
        auto& target = cpu_record(cpu);
        const auto sent = cpu_record(current_cpu()).ipis_sent.load(std::memory_order_relaxed);
        const auto received = target.ipis_received.load(std::memory_order_acquire);
        send_ipi(cpu, ipi_ping);
        const bool skipped = cpu_record(current_cpu()).ipis_sent.load(std::memory_order_relaxed) == sent
                             && target.ipi_pending.load(std::memory_order_acquire) == 0;
        if (detail::ipi_sender != nullptr)
        {
            detail::ipi_sender(cpu, target.hardware_id);
        }
        static_cast<void>(wait_for([] { return false; }, parked_quiet_ns));
        quiet = skipped && target.ipis_received.load(std::memory_order_acquire) == received
                && state_of(cpu) == CpuState::offline && arch::smp::parked(cpu, target.hardware_id);
    }
    const bool restarted = stopped && restart_secondary_cpu(kernel, cpu).ok() && (online_mask() & bit) != 0
                           && (kernel.scheduler().online_cpus() & bit) != 0 && rcu.participating(cpu);
    bool delivered = false;
    if (restarted)
    {
        // Before userland the CPU idles in wait_local, which takes the IPI.
        const auto before = cpu_record(cpu).ipis_received.load(std::memory_order_acquire);
        send_ipi(cpu, ipi_ping);
        delivered = wait_for(
            [&] { return cpu_record(cpu).ipis_received.load(std::memory_order_acquire) != before; },
            ping_timeout_ns
        );
    }
    const auto verdict = [](bool pass) { return pass ? std::string_view{"pass"} : std::string_view{"fail"}; };
    console("OK_SMP_HOTPLUG_BOOT scope=hardware cpu=1 stop=");
    console(verdict(stopped));
    console(" parked_ipi=");
    console(verdict(quiet));
    console(" restart=");
    console(verdict(restarted));
    console(" ipi=");
    console(verdict(delivered));
    console("\n");
}

// Debug test point with every secondary online: a code publication (the
// module loader's, ok/arch/code_publication.hpp) reaches every other online
// CPU through its IPI, and each synchronizes its instruction fetch with it.
void code_sync_check()
{
    // Republishing a range of existing kernel text changes nothing it holds.
    arch::publish_kernel_code(reinterpret_cast<uptr>(&code_sync_check), 64);
    const auto online = online_cpus();
    const bool synchronized = wait_for([] { return arch::published_code_pending() == 0; }, ping_timeout_ns);
    console("OK_SMP_CODE_SYNC scope=hardware cpus=");
    console_number(online);
    console(" pending=");
    console_number(arch::published_code_pending());
    console(" code_sync=");
    console(synchronized ? std::string_view{"pass"} : std::string_view{"fail"});
    console("\n");
}
#endif

} // namespace

const BringupReport& bringup_report() noexcept
{
    return report;
}

Status start_secondary_cpus(Kernel& kernel)
{
    if (attempted)
    {
        return Status::already_exists("secondary CPU bring-up already ran");
    }
    attempted = true;
    set_state(0, CpuState::boot);
    cpu_record(0).hardware_id = arch::smp::current_hardware_id();
    cpu_record(0).reported_id.store(static_cast<uptr>(cpu_record(0).hardware_id), std::memory_order_release);

    boot::CpuTopologyMap map{};
    auto discovered_status = arch::smp::discover(map);
    report.method = arch::smp::start_method_name(map);
    if (!discovered_status || map.count <= 1 || map.method == boot::CpuStartMethod::none)
    {
        report.discovered = map.count == 0 ? 1 : map.count;
        report.reason = !discovered_status       ? std::string_view{"discovery-failed"}
                        : !map.up_reason.empty() ? map.up_reason
                                                 : std::string_view{"single-cpu"};
        report.method = "unsupported";
        emit_report();
        return Status::success();
    }
    report.discovered = map.count;
    detail::discovered.store(map.count, std::memory_order_release);

    // Secondaries use the execution backend's vectors, translation and per-CPU
    // tables from their first instruction, and the boot CPU's clock bounds the
    // waits below.
    if (auto status = arch::execution::initialize(); !status)
    {
        return status;
    }
    if (auto status = arch::initialize_clock(); !status)
    {
        return status;
    }
    if (auto status = arch::smp::prepare_boot_cpu(map); !status)
    {
        return status;
    }
    detail::ipi_sender = &arch::smp::send_ipi;
    detail::ipi_wake = []() noexcept { ok_interrupt_wake(); };

    // Logical ids follow the firmware order with the boot CPU as 0.
    CpuId next = 1;
    u32 started_mask = 1;
    for (usize index = 0; index < map.count && next < max_cpus; ++index)
    {
        const auto& cpu = map.cpus[index];
        if (index == map.boot_index || !cpu.enabled)
        {
            continue;
        }
        const CpuId logical = next++;
        auto& record = cpu_record(logical);
        record.hardware_id = cpu.hardware_id;
        auto stack = kernel.memory().frames().allocate_contiguous(secondary_stack_pages, stack_charges);
        if (!stack)
        {
            set_state(logical, CpuState::offline);
            continue;
        }
        record.stack_lower = stack.value().address;
        record.stack_top = stack.value().address + secondary_stack_pages * arch::execution::page_size;
        set_state(logical, CpuState::starting);
        if (auto status = arch::smp::start(logical, cpu.hardware_id, record.stack_lower, record.stack_top); !status)
        {
            set_state(logical, CpuState::offline);
            continue;
        }
        // Online only once the CPU itself ran C++ and reported the identity it
        // reads from its own registers.
        const bool came_online = wait_for([&] { return state_of(logical) == CpuState::online; }, start_timeout_ns);
        if (came_online && record.reported_id.load(std::memory_order_acquire) == cpu.hardware_id)
        {
            started_mask |= u32{1} << logical;
        }
        else
        {
            set_state(logical, came_online ? CpuState::halted : CpuState::offline);
#if defined(OK_ARCH_SMP_START)
            arch::smp::abandon(logical, cpu.hardware_id);
#endif
        }
    }
    detail::started.store(started_mask, std::memory_order_release);
    detail::online.store(started_mask, std::memory_order_release);
    report.online = online_cpus();

    // Delivery check: every online secondary acknowledges one ping.
    bool delivered = report.online > 1;
    for (CpuId cpu = 1; cpu < max_cpus; ++cpu)
    {
        if ((started_mask & (u32{1} << cpu)) == 0)
        {
            continue;
        }
        const auto before = cpu_record(cpu).ipis_received.load(std::memory_order_acquire);
        send_ipi(cpu, ipi_ping);
        delivered = wait_for(
                        [&] { return cpu_record(cpu).ipis_received.load(std::memory_order_acquire) != before; },
                        ping_timeout_ns
                    )
                    && delivered;
    }
    report.ipi = delivered ? "pass" : "fail";
    if (auto status = kernel.publish_cpu_topology(map.count, started_mask); !status)
    {
        return status;
    }
    if (report.online != map.count)
    {
        report.reason = "secondary-start-failed";
    }
    emit_report();
    emit_tlb_report(started_mask);
    bringup_kernel = &kernel;
    hotplug_attach(kernel);
#if defined(OK_ENABLE_TEST_POINTS) && defined(OK_ARCH_SMP_START)
    boot_hotplug_check(kernel);
    code_sync_check();
    ok::test::module_services_smp_check();
    ok::test::module_files_smp_check();
#endif
    return Status::success();
}

Status stop_secondary_cpu([[maybe_unused]] Kernel& kernel, [[maybe_unused]] CpuId cpu)
{
#if defined(OK_ARCH_SMP_START)
    transition_failed = {};
    if (auto status = hotplug_request(cpu); !status)
    {
        return failed("request", status);
    }
    const HotplugTurn turn;
    if (!turn)
    {
        return failed("turn-busy", Status::busy("another CPU hotplug request is running"));
    }
    // The requester only waits for another CPU (its user window, its park):
    // overlap evidence must not count it.
    const SpinningScope waiting;
    const u32 bit = u32{1} << cpu;
    if (state_of(cpu) != CpuState::online || (online_mask() & bit) == 0)
    {
        return failed("not-online", Status::invalid_argument("CPU is not online"));
    }
    auto& record = cpu_record(cpu);
    leave_faults[cpu].store(false, std::memory_order_relaxed);
    // No thread is placed on it any more; its queued ones move now.
    if (auto status = kernel.scheduler().offline_cpu(cpu); !status)
    {
        return failed(status.code() == StatusCode::busy ? "mask-busy" : "scheduler", status);
    }
    // A refused stop must never let the target retire its membership.
    set_state(cpu, CpuState::stopping);
    // Out of user mode first (its window), then its park; a held kernel lock
    // is released for the park wait (wait_unlocked).
    const auto generation = record.user_generation.load(std::memory_order_acquire);
    send_ipi(cpu, ipi_kick | ipi_reschedule);
    if ((generation & 1) != 0)
    {
        static_cast<void>(wait_for(
            [&] { return record.user_generation.load(std::memory_order_acquire) != generation; },
            stop_timeout_ns
        ));
    }
    if (!wait_unlocked(
            [&] { return state_of(cpu) == CpuState::offline && arch::smp::parked(cpu, record.hardware_id); },
            stop_timeout_ns
        ))
    {
        // It may still leave later; until a restart, it takes no work:
        // Kernel::tick schedules only CPUs its topology lists as online.
        static_cast<void>(kernel.topology().mark_halted(cpu));
        return failed("park-timeout", Status::io_error("secondary CPU did not park"));
    }
    static_cast<void>(kernel.topology().mark_offline(cpu));
    if (leave_faults[cpu].load(std::memory_order_relaxed))
    {
        return failed("leave-fault", Status::fault("leaving CPU still recorded a user entry"));
    }
    return Status::success();
#else
    return Status::unsupported("this profile starts no secondary CPUs");
#endif
}

Status restart_secondary_cpu([[maybe_unused]] Kernel& kernel, [[maybe_unused]] CpuId cpu)
{
#if defined(OK_ARCH_SMP_START)
    transition_failed = {};
    if (auto status = hotplug_request(cpu); !status)
    {
        return failed("request", status);
    }
    const HotplugTurn turn;
    if (!turn)
    {
        return failed("turn-busy", Status::busy("another CPU hotplug request is running"));
    }
    // The requester only waits for another CPU (the start and its clock
    // handshake, its first IPI): overlap evidence must not count it.
    const SpinningScope waiting;
    const u32 bit = u32{1} << cpu;
    auto& record = cpu_record(cpu);
    if ((online_mask() & bit) != 0 || state_of(cpu) != CpuState::offline || record.stack_top == 0
        || !arch::smp::parked(cpu, record.hardware_id) || rcu.participating(cpu))
    {
        return failed("not-parked", Status::invalid_argument("CPU is not parked"));
    }
    // Same stack, same start path; the counters stay cumulative.
    record.ipi_pending.store(0, std::memory_order_relaxed);
    record.reported_id.store(~uptr{0}, std::memory_order_relaxed);
    set_state(cpu, CpuState::starting);
    if (auto status = arch::smp::start(cpu, record.hardware_id, record.stack_lower, record.stack_top); !status)
    {
        set_state(cpu, CpuState::offline);
        const auto reason = arch::smp::start_failure(cpu);
        return failed(reason.empty() ? std::string_view{"start-error"} : reason, status);
    }
    // Online once it ran C++ and reported its identity. It then rejoins the
    // mask (a running CPU joining needs no lock; only leaving does) and must
    // answer an IPI, with any kernel lock hold released: a CPU spinning for
    // the lock may not take IPIs.
    bool came_online = false, identified = false, delivered = false;
    static_cast<void>(wait_unlocked(
        [&]
        {
            if (state_of(cpu) != CpuState::online)
            {
                return false;
            }
            came_online = true;
            identified = record.reported_id.load(std::memory_order_acquire) == record.hardware_id;
            if (!identified)
            {
                return true;
            }
            detail::online.fetch_or(bit, std::memory_order_acq_rel);
            const auto before = record.ipis_received.load(std::memory_order_acquire);
            send_ipi(cpu, ipi_ping);
            delivered = wait_for(
                [&]
                {
                    interrupt::serve_local_interrupts();
                    return record.ipis_received.load(std::memory_order_acquire) != before;
                },
                ping_timeout_ns
            );
            return true;
        },
        start_timeout_ns
    ));
    if (!identified)
    {
        // Never online, or not the CPU it was started as: it stays outside.
        set_state(cpu, came_online ? CpuState::halted : CpuState::offline);
        arch::smp::abandon(cpu, record.hardware_id);
        return failed(
            came_online ? "wrong-identity" : "start-timeout",
            Status::io_error("restarted CPU did not come online")
        );
    }
    if (auto status = kernel.scheduler().online_cpu(cpu); !status)
    {
        return failed("scheduler", status);
    }
    static_cast<void>(kernel.topology().mark_starting(cpu));
    static_cast<void>(kernel.topology().mark_online(cpu));
    if (!delivered)
    {
        return failed("ipi-timeout", Status::io_error("restarted CPU did not answer its IPI"));
    }
    return Status::success();
#else
    return Status::unsupported("this profile starts no secondary CPUs");
#endif
}

std::string_view transition_failure() noexcept
{
#if defined(OK_ARCH_SMP_START)
    return transition_failed;
#else
    return {};
#endif
}

HotplugStatistics hotplug_statistics() noexcept
{
#if defined(OK_SMP_HOTPLUG_TEST) && defined(OK_ARCH_SMP_START)
    // The CPU the test cycles, also in reports before its first pass.
    auto statistics = hotplug_stats;
    if (const CpuId cpu = cycled_cpu(); cpu != 0)
    {
        statistics.cpu = cpu;
    }
    return statistics;
#else
    return {};
#endif
}

HotplugFailure hotplug_failure([[maybe_unused]] bool first) noexcept
{
#if defined(OK_SMP_HOTPLUG_TEST) && defined(OK_ARCH_SMP_START)
    return hotplug_failures[first ? 0 : 1];
#else
    return {};
#endif
}

void hotplug_test_pass() noexcept
{
#if defined(OK_SMP_HOTPLUG_TEST) && defined(OK_ARCH_SMP_START)
    const CpuId cpu = cycled_cpu();
    if (bringup_kernel == nullptr || cpu == 0 || current_cpu() != 0 || !kernel_lock.owned_by_current_cpu()
        || native_shutdown_pending())
    {
        return;
    }
    const auto now = arch::monotonic_nanoseconds();
    if (!now)
    {
        return;
    }
    if (hotplug_next == 0 || now.value() < hotplug_next)
    {
        if (hotplug_next == 0)
        {
            hotplug_next = now.value() + hotplug_period_ns;
        }
        return;
    }
    // A stop that timed out leaves the CPU stopping: no restart, a failure.
    // The first step that failed is kept with its reason.
    HotplugFailure failure{};
    if ((online_mask() & (u32{1} << cpu)) != 0)
    {
        if (const auto stopped = stop_secondary_cpu(*bringup_kernel, cpu); !stopped)
        {
            failure = {0, "stop", stopped.message()};
        }
    }
    if (state_of(cpu) != CpuState::offline)
    {
        if (failure.phase.empty())
        {
            failure = {0, "state", "the cycled CPU is not offline"};
        }
    }
    else if (const auto restarted = restart_secondary_cpu(*bringup_kernel, cpu); !restarted && failure.phase.empty())
    {
        failure = {0, "restart", restarted.message()};
    }
    if (failure.phase.empty())
    {
        ++hotplug_stats.cycles;
    }
    else
    {
        ++hotplug_stats.failures;
        failure.cycle = hotplug_stats.cycles + hotplug_stats.failures;
        if (hotplug_failures[0].cycle == 0)
        {
            hotplug_failures[0] = failure;
        }
        hotplug_failures[1] = failure;
    }
    const auto after = arch::monotonic_nanoseconds();
    hotplug_next = (after ? after.value() : now.value()) + hotplug_period_ns;
#endif
}

} // namespace ok::smp

extern "C" [[noreturn]] void ok_smp_secondary_main(ok::smp::CpuId cpu)
{
    using namespace ok::smp;
    auto& record = cpu_record(cpu);
    record.reported_id.store(static_cast<ok::uptr>(ok::arch::smp::current_hardware_id()), std::memory_order_release);
    // A CPU the boot CPU already gave up on stays out: it never serves threads
    // and stays outside the online mask that IPIs and shootdowns cover. (On
    // x86_64 the boot CPU also sends it INIT through arch::smp::abandon, and the
    // trampoline halts a CPU that reads another CPU's start parameters.)
#if defined(__GCC_HAVE_SYNC_COMPARE_AND_SWAP_1)
    auto starting = static_cast<ok::u8>(CpuState::starting);
    const bool admitted = record.state.compare_exchange_strong(
        starting,
        static_cast<ok::u8>(CpuState::online),
        std::memory_order_acq_rel
    );
#elif !defined(OK_ARCH_SMP_START)
    // i386 has no CMPXCHG and runs UP (smp_stub starts no secondary), so
    // this entry is unreachable there; it must still link.
    const bool admitted = false;
#else
#error "a profile that starts secondary CPUs needs a byte compare-exchange"
#endif
    // Wait for the requester to validate the reported hardware identity.
    // An abandoned CPU must never hold the coordinator lock.
    while (admitted && (online_mask() & (ok::u32{1} << cpu)) == 0 && state_of(cpu) == CpuState::online)
    {
        ok::arch::ArchOperations::spin_pause();
    }
    while (!admitted || (online_mask() & (ok::u32{1} << cpu)) == 0)
    {
        ok::arch::smp::wait_local();
    }
#if defined(OK_ARCH_SMP_START)
    if (!rcu.join())
    {
        ok::arch::smp::park_self(cpu);
    }
#endif
    for (;;)
    {
#if defined(OK_ARCH_SMP_START)
        // Hotplug: between steps, so outside user code and holding nothing.
        if (record.state.load(std::memory_order_acquire) == static_cast<ok::u8>(CpuState::stopping))
        {
            leave(cpu);
        }
#endif
        rcu.report_quiescent();
#if defined(OK_ENABLE_TEST_POINTS)
        // The debug SMP module-files race (module_files_smp_check) runs a share here.
        if (ok::test::secondary_test_work(cpu))
        {
            continue;
        }
#endif
        if (ok_smp_secondary_step != nullptr && ok_smp_secondary_step(cpu))
        {
            continue;
        }
        if (rcu_state.enter(RcuMode::idle))
        {
            ok::arch::smp::wait_local();
            rcu_state.resume();
        }
    }
}
