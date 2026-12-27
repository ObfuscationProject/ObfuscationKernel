// The interrupt report: how the kernel loop idled, what the platform lines and
// device event sources did, how driver waits completed, timer interrupt latency
// and the interval timer counters (OK_IRQ_PLATFORM, OK_IRQ_EVENTS,
// OK_IRQ_COMPLETIONS, OK_TIMER_LATENCY, OK_TIMERS), with secondary CPUs
// what each CPU did (OK_SMP_CPUS, OK_SMP_IRQS), socket waits (OK_NET_WAITS),
// the kernel-free work (OK_SMP_KERNEL lines) and, with the
// smp_hotplug_test knob, the CPU hotplug cycles (OK_SMP_HOTPLUG, and for a
// failed cycle OK_SMP_HOTPLUG_FAILURE with the failing step), then the
// lock checks and fine-lock evidence (OK_SMP_KERNEL_CHECKS, OK_SMP_LOCKS,
// OK_SMP_WAKE, OK_SMP_MM, OK_SMP_AUDIT), then the user CPU hotplug requests
// (OK_SMP_HOTPLUG_USER, hotplug.cpp).
#include "../../fs/ext4/latch.hpp"
#include "../../fs/ram_lookup_stats.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/hotplug.hpp"
#include "private.hpp"

namespace ok::user::native
{
// How the kernel loop idled, what the platform lines delivered, how the device
// event sources were served (driven:posted:served:polled) and what woke the
// waits that completed ready or timed out; once the interrupt service runs.
namespace
{
void report_interrupt_lines()
{
    // Final reporting reads counters after device admission closed.
    if (!interrupt::platform_irqs_started() && !shutdown_admission_closed)
    {
        return;
    }
    const auto irqs = interrupt::platform_irq_statistics();
    emit_line("OK_IRQ_PLATFORM scope=hardware waits=");
    emit_number(irqs.waits);
    emit(" ticks=");
    emit_number(irqs.ticks);
    emit(" delivered=");
    emit_number(irqs.delivered);
    emit(" serviced=");
    emit_number(irqs.serviced);
    emit(" user_interrupts=");
    emit_number(entry_total(&EntryCpu::interrupts));
    emit(" spurious=");
    emit_number(irqs.spurious);
    emit(" controller_errors=");
    emit_number(irqs.controller_errors);
    // Bound lines as line:delivered.
    emit(" lines=");
    bool first = true;
    for (usize line = 0; line < interrupt::max_irq_lines; ++line)
    {
        const auto id = static_cast<interrupt::IrqLine>(line);
        if (!interrupt::platform_irq_bound(id))
        {
            continue;
        }
        if (!first)
        {
            emit(",");
        }
        first = false;
        emit_number(line);
        emit(":");
        emit_number(interrupt::platform_irq_delivered(id));
    }
    emit("\nOK_IRQ_EVENTS scope=hardware");
    constexpr std::string_view sources[interrupt::event_source_count]{"console", "input", "network", "audio"};
    for (usize source = 0; source < interrupt::event_source_count; ++source)
    {
        const auto events = interrupt::event_statistics(static_cast<interrupt::EventSource>(source));
        if (source == static_cast<usize>(interrupt::EventSource::audio) && !events.driven && !events.polled)
        {
            continue;
        }
        emit(" ");
        emit(sources[source]);
        emit("=");
        emit_number(events.driven ? 1 : 0);
        emit(":");
        emit_number(events.posted);
        emit(":");
        emit_number(events.served);
        emit(":");
        emit_number(events.polled);
    }
    if (runtime_kernel)
    {
        const auto& scheduler = runtime_kernel->scheduler();
        emit(" wakes=thread:");
        emit_number(scheduler.wakes(sched::WakeSource::thread));
        emit(",timer:");
        emit_number(scheduler.wakes(sched::WakeSource::timer));
        emit(",interrupt:");
        emit_number(scheduler.wakes(sched::WakeSource::interrupt));
        emit(",poll:");
        emit_number(scheduler.wakes(sched::WakeSource::poll));
    }
    // Driver waits as interrupt:polled.
    emit("\nOK_IRQ_COMPLETIONS scope=hardware");
    constexpr std::string_view waits[interrupt::device_wait_count]{"block", "entropy", "transmit"};
    for (usize device = 0; device < interrupt::device_wait_count; ++device)
    {
        const auto completed = interrupt::device_wait_statistics(static_cast<interrupt::DeviceWait>(device));
        emit(" ");
        emit(waits[device]);
        emit("=");
        emit_number(completed.interrupt);
        emit(":");
        emit_number(completed.polled);
    }
    // Timer interrupts after their programmed expiry, as samples:min:p50:p99:max;
    // the percentiles are bucket bounds within an eighth of their value.
    emit("\nOK_TIMER_LATENCY scope=hardware unit=ns");
    constexpr std::string_view wakes[2]{"idle", "user"};
    for (usize wake = 0; wake < 2; ++wake)
    {
        const auto latency = interrupt::timer_latency(static_cast<interrupt::TimerWake>(wake));
        emit(" ");
        emit(wakes[wake]);
        emit("=");
        emit_number(latency.count());
        emit(":");
        emit_number(latency.minimum());
        emit(":");
        emit_number(latency.percentile(500));
        emit(":");
        emit_number(latency.percentile(990));
        emit(":");
        emit_number(latency.maximum());
    }
    emit("\n");
#if defined(OK_NATIVE_SIGNAL_RUNTIME)                                                                                  \
    && (defined(__i386__) || defined(__x86_64__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv)       \
        || defined(__loongarch64) || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
    // Interval timers once any was armed: settings, expiries, signals queued,
    // rearms after a dequeue and steps an expiry stayed owed.
    const auto timers = private_timer_counters();
    if (timers.armed)
    {
        emit_line("OK_TIMERS scope=hardware armed=");
        emit_number(timers.armed);
        emit(" expired=");
        emit_number(timers.expired);
        emit(" signalled=");
        emit_number(timers.signalled);
        emit(" rearmed=");
        emit_number(timers.dequeued);
        emit(" retried=");
        emit_number(timers.retried);
        emit("\n");
    }
#endif
    // With secondary CPUs started, what each CPU did: user entries, local
    // timer ticks, IPIs received and sent, and shootdowns it waited for. The
    // CPUs bring-up started, a hotplug-parked one included (online= counts
    // them), so the per-CPU counters stay comparable across reports.
    const auto started = smp::started_mask();
    if (smp::started_cpus() < 2)
    {
        return;
    }
    emit_line("OK_SMP_CPUS scope=hardware online=");
    emit_number(smp::started_cpus());
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((started & (u32{1} << cpu)) == 0)
        {
            continue;
        }
        const auto& record = smp::cpu_record(cpu);
        emit(" cpu");
        emit_number(cpu);
        emit("=");
        emit_number(record.user_entries.load(std::memory_order_relaxed));
        emit(":");
        emit_number(record.local_ticks.load(std::memory_order_relaxed));
        emit(":");
        emit_number(record.ipis_received.load(std::memory_order_relaxed));
        emit(":");
        emit_number(record.ipis_sent.load(std::memory_order_relaxed));
        emit(":");
        emit_number(record.shootdowns.load(std::memory_order_relaxed));
    }
    // Where device interrupts were served: per CPU, top halves run there,
    // lines whose bottom halves it drained and interrupt waits it entered;
    // then each bound line as line@target CPU.
    emit("\nOK_SMP_IRQS scope=hardware");
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((started & (u32{1} << cpu)) == 0)
        {
            continue;
        }
        const auto share = interrupt::platform_irq_cpu_statistics(cpu);
        emit(" cpu");
        emit_number(cpu);
        emit("=");
        emit_number(share.delivered);
        emit(":");
        emit_number(share.serviced);
        emit(":");
        emit_number(share.waits);
    }
    emit(" routes=");
    first = true;
    for (usize line = 0; line < interrupt::max_irq_lines; ++line)
    {
        const auto id = static_cast<interrupt::IrqLine>(line);
        if (!interrupt::platform_irq_bound(id))
        {
            continue;
        }
        if (!first)
        {
            emit(",");
        }
        first = false;
        emit_number(line);
        emit("@");
        emit_number(interrupt::platform_irq_target(id));
    }
    emit("\n");
}

// The first lock violation each CPU reported since the runtime armed its
// checks, and each CPU's count at that point: violations before it (the
// boot test point's deliberate one) are not the runtime's.
struct alignas(64) FirstViolation
{
    std::atomic<bool> recorded{};
    smp::LockViolation violation{};
};

constinit std::array<FirstViolation, smp::max_cpus> first_violations{};
constinit std::array<u64, smp::max_cpus> violation_baseline{};
// Lock class counts at that point (the boot test points take locks too),
// as acquired and contended.
constinit std::array<std::array<u64, 2>, smp::lock_stat_count> lock_stat_baseline{};

// Runs on the violating CPU inside the lock checks: it records, never emits.
void record_lock_violation(const smp::LockViolation& violation) noexcept
{
    if (violation.cpu >= smp::max_cpus)
    {
        return;
    }
    auto& first = first_violations[violation.cpu];
    if (first.recorded.load(std::memory_order_relaxed))
    {
        return;
    }
    first.violation = violation;
    first.recorded.store(true, std::memory_order_release);
}

[[maybe_unused]] u64 runtime_lock_violations(smp::CpuId cpu)
{
    const auto count = smp::lock_violation_count(cpu);
    return count > violation_baseline[cpu] ? count - violation_baseline[cpu] : 0;
}

u64 runtime_lock_stat(smp::LockStat stat, bool contended)
{
    if (stat == smp::LockStat::none)
    {
        return 0;
    }
    const auto count = smp::lock_stat_total(stat, contended);
    const auto base = lock_stat_baseline[static_cast<usize>(stat)][contended ? 1 : 0];
    return count > base ? count - base : 0;
}

void report_lock_failures()
{
    // The first failure per CPU, to locate a non-zero count.
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (first_violations[cpu].recorded.load(std::memory_order_acquire))
        {
            const auto& violation = first_violations[cpu].violation;
            emit("OK_SMP_KERNEL_VIOLATION scope=hardware cpu=");
            emit_number(cpu);
            emit(" kind=");
            emit_number(static_cast<u32>(violation.kind));
            emit(" held=");
            emit_number(static_cast<u32>(violation.held));
            emit(" wanted=");
            emit_number(static_cast<u32>(violation.wanted));
            emit("\n");
        }
        if (const char* site = smp::kernel_cpus[cpu].first_site.load(std::memory_order_relaxed))
        {
            emit("OK_SMP_KERNEL_ASSERT scope=hardware cpu=");
            emit_number(cpu);
            emit(" site=");
            emit(site);
            emit("\n");
        }
    }
}

// Kernel work without the big kernel lock (spec 5, the WP6 format), on every
// profile once the runtime armed its checks:
//   OK_SMP_KERNEL               free and locked syscalls, free steps, the
//                               overlap of free syscalls with other CPUs'
//                               work, bail-outs, the kernel lock's use and
//                               the lock checks; per CPU
//                               free:concurrent:witnessed:bkl_acquired:bkl_contended:bkl_syscalls;
//   OK_SMP_KERNEL_FREE_SYSCALLS the named identity, clock and file calls that ran free;
//   OK_SMP_KERNEL_FREE_FAMILIES / OK_SMP_KERNEL_BKL_FAMILIES /
//   OK_SMP_KERNEL_BAIL_FAMILIES every dispatched syscall (and copy-on-write
//                               fault) by family: free, held, or a bail-out
//                               (a call of an unlocked row that a runtime
//                               check sent to the lock);
//   OK_SMP_KERNEL_VIOLATION, OK_SMP_KERNEL_ASSERT the first failure per CPU.
// The smp_unlocked=n arm prints the same lines with nothing free.
void report_kernel_free()
{
    // Only once the runtime armed its checks: the violation baseline is set.
    if (!smp::bkl_checks_armed.load(std::memory_order_acquire))
    {
        return;
    }
    u64 parallel = 0, acquired = 0, contended = 0, violations = 0, depth = 0;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        const auto max = smp::free_cpus[cpu].max_free_parallel.load(std::memory_order_relaxed);
        parallel = max > parallel ? max : parallel;
        acquired += smp::bkl_cpus[cpu].acquired.load(std::memory_order_relaxed);
        contended += smp::bkl_cpus[cpu].contended.load(std::memory_order_relaxed);
        violations += runtime_lock_violations(cpu);
        const u64 deepest = smp::lock_debug_max_depth(cpu);
        depth = deepest > depth ? deepest : depth;
    }
    auto field = [](std::string_view name, u64 value)
    {
        emit(" ");
        emit(name);
        emit("=");
        emit_number(value);
    };
    emit_line("OK_SMP_KERNEL scope=hardware debug=");
    emit_number(smp::lock_debug_enabled ? 1 : 0);
    field("online", smp::started_cpus());
    field("free_syscalls", smp::free_total(&smp::FreeCpu::free_syscalls));
    field("bkl_syscalls", smp::free_total(&smp::FreeCpu::bkl_syscalls));
    field("free_steps", smp::free_total(&smp::FreeCpu::free_steps));
    field("free_concurrent", smp::free_total(&smp::FreeCpu::free_concurrent));
    field("free_witnessed", smp::free_total(&smp::FreeCpu::free_witnessed));
    field("max_free_parallel", parallel);
    field("bail_outs", smp::free_total(&smp::FreeCpu::bail_outs));
    field("bkl_acquired", acquired);
    field("bkl_contended", contended);
    field("lock_violations", violations);
    field("max_lock_depth", depth);
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((smp::started_mask() & (u32{1} << cpu)) == 0)
        {
            continue;
        }
        const auto& free = smp::free_cpus[cpu];
        const auto& lock = smp::bkl_cpus[cpu];
        emit(" cpu");
        emit_number(cpu);
        emit("=");
        emit_number(free.free_syscalls.load(std::memory_order_relaxed));
        emit(":");
        emit_number(free.free_concurrent.load(std::memory_order_relaxed));
        emit(":");
        emit_number(free.free_witnessed.load(std::memory_order_relaxed));
        emit(":");
        emit_number(lock.acquired.load(std::memory_order_relaxed));
        emit(":");
        emit_number(lock.contended.load(std::memory_order_relaxed));
        emit(":");
        emit_number(free.bkl_syscalls.load(std::memory_order_relaxed));
    }
    emit("\nOK_SMP_KERNEL_FREE_SYSCALLS scope=hardware");
    for (usize name = 0; name < smp::free_syscall_count; ++name)
    {
        u64 total = 0;
        for (const auto& cpu : smp::free_cpus)
        {
            total += cpu.named[name].load(std::memory_order_relaxed);
        }
        field(smp::free_syscall_names[name], total);
    }
    using Families = std::array<std::atomic<uptr>, smp::kernel_family_count>;

    struct FamilyLine
    {
        std::string_view head;
        Families smp::FreeCpu::* counts;
    };

    for (const auto& line :
         {FamilyLine{"\nOK_SMP_KERNEL_FREE_FAMILIES scope=hardware", &smp::FreeCpu::free_families},
          FamilyLine{"\nOK_SMP_KERNEL_BKL_FAMILIES scope=hardware", &smp::FreeCpu::bkl_families},
          FamilyLine{"\nOK_SMP_KERNEL_BAIL_FAMILIES scope=hardware", &smp::FreeCpu::bail_families}})
    {
        emit(line.head);
        for (usize family = 0; family < smp::kernel_family_count; ++family)
        {
            u64 total = 0;
            for (const auto& cpu : smp::free_cpus)
            {
                total += (cpu.*line.counts)[family].load(std::memory_order_relaxed);
            }
            field(smp::kernel_family_names[family], total);
        }
    }
    // On how many CPUs each family ran free (WP7a: the I/O families must run
    // free on two or more CPUs of an SMP stress boot).
    emit("\nOK_SMP_KERNEL_FREE_FAMILY_CPUS scope=hardware");
    for (usize family = 0; family < smp::kernel_family_count; ++family)
    {
        u64 cpus = 0;
        for (const auto& cpu : smp::free_cpus)
        {
            cpus += cpu.free_families[family].load(std::memory_order_relaxed) != 0;
        }
        field(smp::kernel_family_names[family], cpus);
    }
    emit("\n");
    report_lock_failures();
}

// The smp_hotplug_test knob: stop/restart cycles of the cycled CPU that
// completed and that failed, with secondary CPUs started.
void report_hotplug()
{
#if defined(OK_SMP_HOTPLUG_TEST)
    if (smp::started_cpus() < 2)
    {
        return;
    }
    const auto hotplug = smp::hotplug_statistics();
    emit_line("OK_SMP_HOTPLUG scope=hardware cycles=");
    emit_number(hotplug.cycles);
    emit(" failures=");
    emit_number(hotplug.failures);
    emit(" cpu=");
    emit_number(hotplug.cpu);
    emit("\n");
    // The first and the latest failed cycle with the failing step's reason.
    for (const bool first : {true, false})
    {
        const auto failure = smp::hotplug_failure(first);
        if (!failure.cycle || (!first && hotplug.failures < 2))
        {
            continue;
        }
        emit_line("OK_SMP_HOTPLUG_FAILURE scope=hardware which=");
        emit(first ? "first" : "latest");
        emit(" cycle=");
        emit_number(failure.cycle);
        emit(" phase=");
        emit(failure.phase);
        emit(" reason=\"");
        emit(failure.reason);
        emit("\"\n");
    }
#endif
}

// The lock order's assertion counters and the fine-lock evidence, after the
// lines above, on every profile once the runtime armed its checks:
//   OK_SMP_KERNEL_CHECKS every check counter and the deepest lock nesting;
//   OK_SMP_LOCKS         per lock class acquired:contended since the checks
//                        were armed (acquisitions in debug kernels only);
//   OK_SMP_WAKE, OK_SMP_MM, OK_SMP_AUDIT the wakeup, memory and audit
//                        counters;
//   OK_SMP_CHECK_SITE    the first failed check per CPU.
constexpr std::string_view check_line = "OK_SMP_KERNEL_CHECKS scope=hardware debug=";

void report_check_sites()
{
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
#if defined(OK_LOCK_DEBUG)
        {
            const auto record = smp::rcu_diagnostics(cpu);
            if (const char* site = record.first_site)
            {
                emit("OK_SMP_RCU_SITE scope=hardware cpu=");
                emit_number(cpu);
                emit(" site=");
                emit(site);
                if (const auto* reader = record.first_reader)
                {
                    emit(" reader=");
                    emit(reader);
                }
                emit("\n");
            }
        }
#endif
        if (const char* site = smp::check_cpus[cpu].first_site.load(std::memory_order_relaxed))
        {
            emit("OK_SMP_CHECK_SITE scope=hardware cpu=");
            emit_number(cpu);
            emit(" site=");
            emit(site);
            emit("\n");
        }
    }
}

void report_kernel_checks(bool failures_only = false)
{
    if (!smp::bkl_checks_armed.load(std::memory_order_acquire))
    {
        return;
    }
    auto field = [](std::string_view name, u64 value)
    {
        emit(" ");
        emit(name);
        emit("=");
        emit_number(value);
    };
    auto kernel_sum = [](std::atomic<uptr> smp::KernelCpu::* counter)
    {
        u64 total = 0;
        for (const auto& cpu : smp::kernel_cpus)
        {
            total += (cpu.*counter).load(std::memory_order_relaxed);
        }
        return total;
    };
    u64 violations = 0, depth = 0;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        violations += runtime_lock_violations(cpu);
        const u64 deepest = smp::lock_debug_max_depth(cpu);
        depth = deepest > depth ? deepest : depth;
    }
    emit_line(check_line);
    emit_number(smp::lock_debug_enabled ? 1 : 0);
    field("lock_violations", violations);
    field("bkl_asserts", kernel_sum(&smp::KernelCpu::bkl_asserts));
    field("wait_depth_asserts", kernel_sum(&smp::KernelCpu::depth_asserts));
    for (usize check = 0; check < smp::kernel_check_count; ++check)
    {
        field(smp::kernel_check_names[check], smp::check_total(static_cast<smp::KernelCheck>(check)));
    }
#if defined(OK_LOCK_DEBUG)
    for (usize check = 0; check < smp::rcu_check_names.size(); ++check)
    {
        u64 total = 0;
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            total += smp::rcu_diagnostics(cpu).counts[check];
        }
        field(smp::rcu_check_names[check], total);
    }
#endif
    field("max_lock_depth", depth);
    emit("\n");
    if (failures_only)
    {
        report_check_sites();
        return;
    }
    emit_line("OK_SMP_LOCKS scope=hardware debug=");
    emit_number(smp::lock_debug_enabled ? 1 : 0);
    for (usize stat = 0; stat < smp::lock_stat_count; ++stat)
    {
        const auto which = static_cast<smp::LockStat>(stat);
        emit(" ");
        emit(smp::lock_stat_names[stat]);
        emit("=");
        emit_number(runtime_lock_stat(which, false));
        emit(":");
        emit_number(runtime_lock_stat(which, true));
    }
#if defined(OK_LOCK_DEBUG)
    const auto ram = fs::ram_lookup_totals();
    emit("\nOK_SMP_RAM_LOOKUP scope=hardware");
#if defined(OK_RAM_DIRECTORY_INDEX)
    field("indexed", 1);
#else
    field("indexed", 0);
#endif
    field("components", ram.components);
    field("ram_topology", ram.topology);
    field("eligible", ram.eligible);
    field("eligible_topology", ram.eligible_topology);
#endif
    emit("\nOK_SMP_WAKE scope=hardware");
    field("remote", smp::evidence_total(&smp::EvidenceCpu::remote_wakes));
    field("ipis", smp::evidence_total(&smp::EvidenceCpu::wake_ipis));
    field("probes", smp::evidence_total(&smp::EvidenceCpu::probes));
    field("steals", smp::evidence_total(&smp::EvidenceCpu::steals));
    field("deadline_late_max_us", smp::evidence_max(&smp::EvidenceCpu::deadline_late_max_us));
    field("unqueued", smp::evidence_total(&smp::EvidenceCpu::unqueued));
    field("poll_retry", smp::evidence_total(&smp::EvidenceCpu::poll_retries));
    field("group_waits", smp::evidence_total(&smp::EvidenceCpu::group_waits));
    field("frozen_skips", smp::evidence_total(&smp::EvidenceCpu::frozen_skips));
    field("exit_deliveries", smp::evidence_total(&smp::EvidenceCpu::exit_deliveries));
    emit("\nOK_SMP_MM scope=hardware");
    field("mm_acquired", runtime_lock_stat(smp::LockStat::mm, false));
    field("mm_contended", runtime_lock_stat(smp::LockStat::mm, true));
    field("quiesce_rounds", smp::evidence_total(&smp::EvidenceCpu::quiesce_rounds));
    field("kernel_windows", smp::evidence_total(&smp::EvidenceCpu::kernel_windows));
    field("cow_copied", smp::evidence_total(&smp::EvidenceCpu::cow_copied));
    field("cow_reused", smp::evidence_total(&smp::EvidenceCpu::cow_reused));
    field("retiring_rejects", smp::evidence_total(&smp::EvidenceCpu::retiring_rejects));
    field("protect_pages", smp::evidence_total(&smp::EvidenceCpu::protect_pages));
    field("uaccess_retries", smp::evidence_total(&smp::EvidenceCpu::uaccess_retries));
    field("uaccess_held", smp::evidence_total(&smp::EvidenceCpu::uaccess_held));
    emit("\nOK_SMP_AUDIT scope=hardware");
    field("passes", smp::evidence_total(&smp::EvidenceCpu::audit_passes));
    field("repairs", smp::check_total(smp::KernelCheck::audit_repairs));
    field("poll_ready", smp::check_total(smp::KernelCheck::poll_audit_ready));
    emit("\n");
    report_check_sites();
}

// The first ext4 latch since boot (OK_EXT4_LATCH), once: the site that set
// the mount's sticky failure and the Status message it carried. From then on
// the mount answers writes, creates and fsync with EIO; this line names why.
void report_ext4_latch()
{
    auto& record = fs::ext4_detail::latch_record;
    if (!record.claim_report())
    {
        return;
    }
    const auto cause = record.first();
    emit_line("OK_EXT4_LATCH scope=hardware site=");
    emit(cause.site);
    emit(" reason=\"");
    emit(cause.reason);
    emit("\"\n");
}
} // namespace

void report_interrupts()
{
    report_ext4_latch();
    report_interrupt_lines();
    report_network_waits();
    report_kernel_free();
    report_hotplug();
    report_kernel_checks();
    report_cpu_hotplug();
    flush_emit();
}

inline namespace runtime_detail
{
void arm_kernel_checks()
{
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        violation_baseline[cpu] = smp::lock_violation_count(cpu);
    }
    for (usize stat = 0; stat < smp::lock_stat_count; ++stat)
    {
        for (usize contended = 0; contended < 2; ++contended)
        {
            lock_stat_baseline[stat][contended] =
                smp::lock_stat_total(static_cast<smp::LockStat>(stat), contended != 0);
        }
    }
    smp::lock_violation_handler = record_lock_violation;
    smp::arm_bkl_checks();
}
} // namespace runtime_detail

inline namespace runtime_detail
{
void report_transmit_backlog(const Kernel::TransmitStats& tx)
{
    if (!tx.direct && !tx.queued && !tx.refused)
    {
        return;
    }
    emit_line("OK_NET_TX scope=hardware direct=");
    emit_number(tx.direct);
    emit(" queued=");
    emit_number(tx.queued);
    emit(" flushed=");
    emit_number(tx.flushed);
    emit(" refused=");
    emit_number(tx.refused);
    emit(" dropped=");
    emit_number(tx.dropped);
    emit(" pending=");
    emit_number(tx.pending);
    emit("\n");
}

void report_exit()
{
#ifdef OK_NATIVE_EXIT_REPORTS
    emit_pool_stats();
    emit_entry_stack_stats();
#else
    if (page_pool.quarantined_kernel_page_count())
    {
        emit_pool_stats();
    }
    else
    {
        report_open_refusals();
    }
    static u64 last_rejections{};
    const auto rejections = entry_total(&EntryCpu::rejections);
    if (entry_stacks.accounting().quarantined_slots || rejections != last_rejections)
    {
        last_rejections = rejections;
        if (emit_entry_stack_stats())
        {
            return; // Already emitted the full interrupt and network reports.
        }
    }
    report_ext4_latch();
    if (smp::bkl_checks_armed.load(std::memory_order_acquire))
    {
        for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if (first_violations[cpu].recorded.load(std::memory_order_acquire)
#if defined(OK_LOCK_DEBUG)
                || smp::rcu_diagnostics(cpu).first_site
#endif
                || smp::kernel_cpus[cpu].first_site.load(std::memory_order_relaxed)
                || smp::check_cpus[cpu].first_site.load(std::memory_order_relaxed))
            {
                report_lock_failures();
                report_kernel_checks(true);
                break;
            }
        }
    }
#if defined(OK_SMP_HOTPLUG_TEST)
    if (smp::hotplug_statistics().failures)
    {
        report_hotplug();
    }
#endif
    if (smp::started_cpus() >= 2 && smp::hotplug::statistics().failures)
    {
        report_cpu_hotplug();
    }
    if (interrupt::platform_irqs_started() && interrupt::platform_irq_statistics().controller_errors)
    {
        report_interrupt_lines();
    }
    report_network_waits(true);
#endif
}

void report_network_waits(bool failures_only)
{
    const auto report = network_report();
    if (!failures_only || report.tx_changed)
    {
        report_transmit_backlog(report.tx);
    }
    const auto& tcp = report.tcp;
    const auto& udp = report.udp;
    if (failures_only && !report.waits_changed)
    {
        return;
    }
    if (!tcp.queued && !tcp.unqueued && !udp.queued && !udp.unqueued)
    {
        return;
    }
    emit_line("OK_NET_WAITS scope=hardware tcp_queued=");
    emit_number(tcp.queued);
    emit(" tcp_evaluated=");
    emit_number(tcp.evaluated);
    emit(" tcp_unqueued=");
    emit_number(tcp.unqueued);
    emit(" udp_queued=");
    emit_number(udp.queued);
    emit(" udp_evaluated=");
    emit_number(udp.evaluated);
    emit(" udp_unqueued=");
    emit_number(udp.unqueued);
    emit("\n");
}
} // namespace runtime_detail
} // namespace ok::user::native
