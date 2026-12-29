#pragma once

#include "../clock_counter.hpp"
#include "../x86_64/lapic.hpp"
#include "ok/arch/clock.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/return_work.hpp"
#include "pit.hpp"

#include <optional>

namespace ok::arch::x86
{
inline bool mapped_apic()
{
    if (!(cpuid(1).d & (1u << 9)))
    {
        return false;
    }
    u32 low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(0x1b));
    return !high && (low & ~0x3ffu) == (lapic::base | 0x800);
}

// Boot publishes the rate before STARTUP. Only the local CPU touches the
// register state and the sample used to measure interrupt latency.
inline constinit u64 local_hz{};
#if defined(OK_ARCH_TARGET_X86_64)
inline constinit TimerWatch watches[ok::smp::max_cpus]{};
#endif
struct alignas(64) PcTimer
{
    Shot user{Shot::never, Shot::slice};
    UserShot retained{};
    bool managed{};
    u64 origin{}, ticks{};
    bool local{}, pit{};

    static void out(u16 port, u8 value)
    {
        asm volatile("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
    }

    static void setup(bool boot)
    {
        lapic::reg(lapic::task_priority) = 0;
        lapic::reg(lapic::lvt_lint0) = lapic::delivery_extint | (boot ? 0 : lapic::lvt_masked);
        lapic::reg(lapic::lvt_lint1) = boot ? lapic::delivery_nmi : lapic::delivery_nmi | lapic::lvt_masked;
        lapic::reg(lapic::lvt_error) = lapic::lvt_masked;
        lapic::reg(lapic::spurious) = lapic::software_enable | lapic::spurious_vector;
        lapic::reg(lapic::lvt_timer) = lapic::lvt_masked | lapic::timer_vector;
        lapic::reg(lapic::timer_divide) = 3;
        lapic::reg(lapic::timer_initial) = 0;
        lapic::reg(lapic::lvt_timer) = lapic::timer_vector;
    }

    static void initialize()
    {
        Pit::stop(out);
#if defined(OK_KERNEL_FREESTANDING)
        if (mapped_apic() && initialize_clock())
        {
            setup(true);
            const auto tsc = clock_frequency();
            // Relative one-shots never put a corrected TSC in a raw MSR.
            for (unsigned attempt = 0; attempt < 4; ++attempt)
            {
                lapic::reg(lapic::lvt_timer) = lapic::lvt_masked | lapic::timer_vector;
                const auto before = detail::read_clock_counter();
                lapic::reg(lapic::timer_initial) = ~u32{0};
                const auto start = detail::read_clock_counter();
                u64 end = start;
                for (unsigned n = 0; end - start < tsc / 500 && n < 2'000'000; ++n)
                {
                    end = detail::read_clock_counter();
                }
                const auto elapsed = ~u32{0} - lapic::reg(lapic::timer_current);
                const auto after = detail::read_clock_counter();
                lapic::reg(lapic::timer_initial) = 0;
                const auto rate = local_rate(tsc, end - start, elapsed, (start - before) + (after - end));
                if (rate.hz)
                {
                    local_hz = rate.hz;
                    lapic::reg(lapic::lvt_timer) = lapic::timer_vector;
                    report_rate("OK_TIMER", rate);
                    return;
                }
            }
        }
        report_rate("OK_TIMER", {pit_hz, "pit.0"});
#endif
    }

    void cancel()
    {
        retained.live = false;
        if (local)
        {
            lapic::reg(lapic::timer_initial) = 0;
#if defined(OK_ARCH_TARGET_X86_64)
            watches[ok::smp::current_cpu()].stop();
#endif
        }
        if (pit)
        {
            Pit::stop(out);
        }
        local = pit = false;
        ticks = 0;
    }

    bool arm(Shot shot, bool idle, bool direct = false, ok::smp::CpuId cpu = ok::smp::current_cpu())
    {
        const bool owned = !idle && !direct;
        if (owned && retained.matches(shot) && !ok::smp::return_work[cpu].pending())
        {
            return true;
        }
        return program(shot, idle, direct, cpu);
    }

    [[gnu::noinline]] bool program(Shot shot, bool idle, bool direct, ok::smp::CpuId cpu)
    {
        const bool boot = cpu == 0;
        const bool owned = !idle && !direct;
        if (retained.live || local || pit)
        {
            cancel();
        }
        if (owned)
        {
            retained.remember(shot);
        }
        u64 ns = shot.limit;
#if defined(OK_KERNEL_FREESTANDING)
#if defined(OK_ARCH_TARGET_X86_64)
        std::optional<Result<u64>> sampled;
        if (boot && ok::smp::online_mask() != 1)
        {
            const auto& current = sampled.emplace(monotonic_nanoseconds());
            if (current)
            {
                for (ok::smp::CpuId peer = 1; peer < ok::smp::max_cpus; ++peer)
                {
                    shot.earlier(
                        watches[peer].review(current.value(), [peer] { ok::smp::send_ipi(peer, ok::smp::ipi_kick); })
                    );
                }
            }
        }
        if (ok::smp::retry_wakes() && shot.limit > Shot::slice)
        {
            shot.limit = Shot::slice;
        }
#endif
        // An earlier kick may have been served while entering the kernel gates.
        if (!idle && !direct && ok::smp::return_work[cpu].pending() && shot.limit > Shot::slice)
        {
            shot.limit = Shot::slice;
        }
        if (shot.target == Shot::never && shot.limit == Shot::never)
        {
            return true;
        }
#if defined(OK_ARCH_TARGET_X86_64)
        const auto now = sampled ? *sampled : monotonic_nanoseconds();
#else
        const auto now = monotonic_nanoseconds();
#endif
        ns = now ? shot.delay(now.value()) : Shot::slice;
        if (idle && (!now || !ns))
        {
            return false;
        }
        // Always give a user entry a chance to make progress on a due target.
        if (!idle && ns < 10000)
        {
            ns = 10000;
        }
#if defined(OK_ARCH_TARGET_X86_64)
        if (!boot && now && !direct && watches[cpu].start(now.value()))
        {
            ok::smp::return_work[0].post();
        }
#endif
        origin = detail::read_clock_counter();
        const auto duration = time::duration_ticks(ns, clock_frequency());
        ticks = duration ? duration.value() : Shot::never;
#endif
        // Standalone execution probes exercise the PIT through both routes.
        const auto counts = Shot::program(ns, boot && direct ? 0 : local_hz, boot);
        local = counts.local != 0;
        pit = counts.pit != 0;
        if (local)
        {
            lapic::reg(lapic::timer_initial) = counts.local;
        }
        if (pit)
        {
            Pit::once(out, counts.pit);
        }
#if defined(OK_KERNEL_FREESTANDING)
        if (idle && detail::read_clock_counter() - origin >= ticks)
        {
            cancel();
            return false;
        }
#else
        static_cast<void>(idle);
#endif
        return true;
    }

    void fired(interrupt::TimerWake wake)
    {
        retained.live = false;
#if defined(OK_ARCH_TARGET_X86_64)
        if (ok::smp::current_cpu() != 0)
        {
            ok::smp::local_tick();
            return;
        }
#endif
#if defined(OK_KERNEL_FREESTANDING)
        if (ticks)
        {
            interrupt::record_timer_latency(
                wake,
                Shot::late(detail::read_clock_counter(), origin, ticks),
                clock_frequency()
            );
        }
#else
        static_cast<void>(wake);
#endif
        ok_interrupt_tick();
    }
};

inline constinit PcTimer timers[ok::smp::max_cpus]{};

inline PcTimer& pc_timer()
{
    return timers[ok::smp::current_cpu()];
}
} // namespace ok::arch::x86
