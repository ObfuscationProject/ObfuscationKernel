#include "../arch/clock_counter.hpp"
#include "../smp/cpu_time.hpp"
#include "event_counter.hpp"
#include "housekeeping.hpp"
#include "idle_deadline.hpp"
#include "isa_irq.hpp"
#include "ok/arch/clock.hpp"
#include "ok/audio/node.hpp"
#include "ok/core/lowest_bit.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/kernel_work.hpp"
#include "ok/smp/return_work.hpp"
#include "pci_irq.hpp"
#include "seat_wake.hpp"
#include "shutdown.hpp"

#if defined(OK_KERNEL_FREESTANDING) && (defined(__x86_64__) || defined(__i386__))
#include "../arch/x86_common/pci_irq.hpp"
#include "../arch/x86_common/timer.hpp"
#endif
#if defined(OK_KERNEL_FREESTANDING) && (defined(__x86_64__) || (defined(__i386__) && defined(OK_ARCH_SMP_START)))
#include "../arch/x86_64/ioapic.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
#elif defined(OK_KERNEL_FREESTANDING) && defined(__i386__)
#include "pic8259.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
#elif defined(OK_KERNEL_FREESTANDING) && (defined(__arm__) || defined(__aarch64__))
#include "../arch/arm_common/gicv2.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
#elif defined(OK_KERNEL_FREESTANDING) && defined(__riscv)
#include "../arch/riscv_common/clint.hpp"
#include "../arch/riscv_common/plic.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
#elif defined(OK_KERNEL_FREESTANDING) && defined(__loongarch64)
#include "../arch/loongarch64/eiointc.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
#elif defined(OK_KERNEL_FREESTANDING) && defined(__mips__)
#include "../arch/mips_common/compare.hpp"
#include "pic8259.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
extern "C" void ok_mips_idle(ok::u32 interrupt_mask);
#elif defined(OK_KERNEL_FREESTANDING) && (defined(__powerpc__) || defined(__PPC__))
#include "../arch/ppc/decrementer.hpp"
#include "../arch/ppc/mpic.hpp"
#define OK_PLATFORM_IRQ_WAIT 1
extern "C" void ok_ppc_idle(ok::u32 msr);
#endif

namespace ok::interrupt
{
// Standalone SMP execution probes may omit the kernel lock configuration.
#if defined(OK_ISOLATED_EXECUTION_PROBE)                                                                               \
    && (defined(__x86_64__) || defined(__aarch64__)                                                                    \
        || (defined(__riscv) && (__riscv_xlen == 64 || defined(OK_ARCH_SMP_START))))
constexpr bool shared_events = true;
#else
constexpr bool shared_events = smp::concurrent_locks || __STDC_HOSTED__;
#endif

// The mask publication and final sequence load are ordered against the
// increment and mask scan. A later IPI stays pending through masked entry.
class EventWait final : private NonCopyable
{
public:
    EventWait(EventSequence& event, usize expected)
        : event_(event)
        , expected_(expected)
    {
        if constexpr (shared_events)
        {
            event_.waiters_.fetch_or(bit_, std::memory_order_seq_cst);
        }
    }

    ~EventWait()
    {
        if constexpr (shared_events)
        {
            event_.waiters_.fetch_and(~bit_, std::memory_order_seq_cst);
        }
    }

    bool unchanged() const
    {
        return event_.observe() == expected_;
    }

private:
    EventSequence& event_;
    const usize expected_;
    const u32 bit_{1u << smp::current_cpu()};
};

void signal_event(EventSequence& event)
{
    if constexpr (shared_events)
    {
        event.sequence_.fetch_add(1, std::memory_order_seq_cst);
        auto others = event.waiters_.load(std::memory_order_seq_cst) & ~(1u << smp::current_cpu());
        while (others)
        {
            smp::send_ipi(static_cast<smp::CpuId>(lowest_bit(others)), smp::ipi_device);
            others &= others - 1;
        }
    }
    else
    {
        // i386 has no atomic add.
        const auto saved = smp::KernelInterruptMask::save_and_disable_interrupts();
        event.sequence_.store(event.observe() + 1, std::memory_order_release);
        smp::KernelInterruptMask::restore_interrupts(saved);
    }
}

namespace
{
constinit std::array<EventSequence, max_irq_lines> line_events{};

struct HaltDeadline : IdleDeadline
{
    const EventWait& event;
    bool loop;
};

// Static dispatch: each profile names its controller here. Profiles without a
// controller driver keep the model chip and never idle on interrupts.
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || (defined(__i386__) && defined(OK_ARCH_SMP_START)))
// The I/O APIC, or the 8259 pair when the MADT describes none.
using PlatformIrqChip = arch::x86::PcMessages<arch::x86::PcIrqChip>;
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__i386__)
using PlatformIrqChip = arch::x86::PcMessages<Pic8259<X86PortIo>>;
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__arm__) || defined(__aarch64__))
using PlatformIrqChip = arch::arm::GicV2;
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv)
using PlatformIrqChip = arch::riscv::Plic;
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__loongarch64)
using PlatformIrqChip = arch::loongarch::Eiointc;
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__mips__)
// Malta maps ISA ports into the GT-64120 PCI I/O window at physical
// 0x18000000, reached uncached through KSEG1.
struct MaltaPortIo
{
#if defined(__mips64)
    static constexpr uptr window = 0xffffffffb8000000ull;
#else
    static constexpr uptr window = 0xb8000000;
#endif
    static u8 in(u16 port)
    {
        return *reinterpret_cast<volatile u8*>(window + port);
    }

    static void out(u16 port, u8 value)
    {
        *reinterpret_cast<volatile u8*>(window + port) = value;
    }

    // GT_PCI0_IACK: one read runs the 8259's acknowledge cycle. The GT-64120's
    // internal registers are little-endian.
    static u8 acknowledge_vector()
    {
#if defined(__mips64)
        constexpr uptr iack = 0xffffffffbbe00c34ull;
#else
        constexpr uptr iack = 0xbbe00c34;
#endif
        u32 value = *reinterpret_cast<volatile u32*>(iack);
#if __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        value = __builtin_bswap32(value);
#endif
        return static_cast<u8>(value);
    }
};

using PlatformIrqChip = Pic8259<MaltaPortIo, false>;
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__powerpc__) || defined(__PPC__))
using PlatformIrqChip = arch::ppc::Mpic;
#else
using PlatformIrqChip = ModelIrqChip;
#endif

// Whether device lines reach secondary CPUs, which therefore wait for devices
// there too: on SMP Arm and RISC-V always, on x86 once the interrupt service
// routes through the I/O APIC (not with the 8259 fallback).
[[nodiscard]] bool secondary_device_lines()
{
#if defined(OK_PLATFORM_IRQ_WAIT)                                                                                      \
    && (defined(__aarch64__) || (defined(__arm__) && defined(OK_ARCH_SMP_START))                                       \
        || (defined(__riscv) && (__riscv_xlen == 64 || defined(OK_ARCH_SMP_START))))
    return true;
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || (defined(__i386__) && defined(OK_ARCH_SMP_START)))
    return arch::x86::ioapic::active();
#elif defined(OK_IRQ_WAIT_TIME_MODEL)
    return model_routed;
#else
    return false;
#endif
}

constinit PlatformIrqChip chip{};
constinit IrqRouter<PlatformIrqChip> router{chip};
constinit std::atomic<bool> started{false};
// Only CPU 0 remains when this becomes true.
constinit std::atomic<bool> retired{};

// One CPU's interrupt state. Only that CPU writes it, with interrupts masked;
// other CPUs read the counters for the report and `waiting` to wake it.
struct alignas(64) CpuInterrupts
{
    std::atomic<usize> waits{};
    std::atomic<usize> ticks{};
    std::atomic<usize> delivered{};
    std::atomic<usize> serviced{};

    struct EventCounts
    {
        EventCounter posted{}, served{}, polled{};
    };

    std::array<EventCounts, event_source_count> events{};
    // Set by a top half, tick or IPI this CPU took; ends its wait.
    std::atomic<bool> woken{};
    // Inside wait_for_interrupt(): the line it waits for (waiting_any for any
    // line, 0 when not waiting). A top half of that line on another CPU sends
    // it an IPI; other lines do not.
    std::atomic<u32> waiting_line{};
};

constexpr u32 waiting_any = ~u32{0};

[[nodiscard]] constexpr u32 waiting_value(IrqLine line)
{
    return static_cast<u32>(line) + 1;
}

constinit std::array<CpuInterrupts, smp::max_cpus> cpu_interrupts{};

CpuInterrupts& local_interrupts()
{
    return cpu_interrupts[smp::current_cpu() < smp::max_cpus ? smp::current_cpu() : 0];
}

// Owner-written counters: a load and a store, no read-modify-write atomic.
void bump(std::atomic<usize>& counter, usize amount = 1)
{
    counter.store(counter.load(std::memory_order_relaxed) + amount, std::memory_order_relaxed);
}

// Each remote waiter for this line or any line needs an IPI.
// The fence orders the pending store before the `waiting_line` loads, against
// the waiter's opposite order.
// Follow a sole waiter so the next completion ends its halt directly.
void wake_waiters(smp::CpuId self, IrqLine line, bool follow)
{
    const u32 others = smp::online_mask() & ~(u32{1} << self);
    if (others == 0)
    {
        return;
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
    usize woken = 0;
    smp::CpuId waiter = 0;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if (const auto waits = cpu_interrupts[cpu].waiting_line.load(std::memory_order_relaxed);
            (others & (u32{1} << cpu)) != 0 && (waits == waiting_any || waits == waiting_value(line)))
        {
            smp::send_ipi(cpu, smp::ipi_device);
            waiter = cpu;
            ++woken;
        }
    }
    if (follow && woken == 1)
    {
        static_cast<void>(router.follow(line, waiter));
    }
}

// Routing policy: the (line mod N)-th of the N online CPUs in `allowed`, in
// logical order. Deterministic for a given set of online CPUs, and it spreads
// consecutive lines (the virtio-mmio slots) over all of them.
smp::CpuId spread_target(IrqLine line, u32 allowed)
{
    allowed &= smp::online_mask();
    usize count = 0;
    for (u32 mask = allowed; mask != 0; mask &= mask - 1)
    {
        ++count;
    }
    if (count == 0)
    {
        return 0;
    }
    usize index = line % count;
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        if ((allowed & (u32{1} << cpu)) != 0 && index-- == 0)
        {
            return cpu;
        }
    }
    return 0;
}

#if defined(OK_PLATFORM_IRQ_WAIT)
[[maybe_unused]] IdleArm idle_arm(IdleDeadline* idle, IdleTimer timer)
{
    return interrupt::idle_arm(idle, timer, arch::detail::monotonic_at_counter, arch::detail::read_clock_counter);
}

void begin_idle_wait(const HaltDeadline* idle)
{
    // Device waits inside syscalls still belong to the caller.
    if (idle && idle->loop)
    {
        smp::cpu_time[smp::current_cpu()].begin_idle_wait();
    }
}

#endif

#if defined(OK_PLATFORM_IRQ_WAIT) || defined(OK_IRQ_WAIT_TIME_MODEL)
bool admit_halt(const HaltDeadline* idle)
{
    if (!idle)
    {
        return true;
    }
    if (idle->target != IdleDeadline::never)
    {
        const auto now = arch::monotonic_nanoseconds();
        if (!now || idle->due(now.value()))
        {
            return false;
        }
    }
    if (!idle->loop && smp::current_cpu() == 0 && sched::idle_window.cancelled())
    {
        return false;
    }
    if (idle->loop
        && (!sched::idle_window.valid() || smp::return_work[smp::current_cpu()].pending() || events_posted()))
    {
        return false;
    }
    return !router.pending() && !local_interrupts().woken.load(std::memory_order_relaxed) && idle->event.unchanged();
}
#endif

#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__arm__) || defined(__aarch64__))
void disarm_idle_tick();
#endif

#if defined(OK_PLATFORM_IRQ_WAIT) && defined(__arm__)
// The physical timer (PPI 30) is a one-shot. The native
// backend reprograms it around each user entry and leaves it disabled.
// CNTP_CVAL keeps the expiry, so the latency is the count past it.
u64 idle_tick_late()
{
    u32 compare_low, compare_high, count_low, count_high;
    asm volatile("mrrc p15, 2, %0, %1, c14" : "=r"(compare_low), "=r"(compare_high));
    asm volatile("isb\nmrrc p15, 0, %0, %1, c14" : "=r"(count_low), "=r"(count_high) : : "memory");
    const u64 compare = (u64{compare_high} << 32) | compare_low, count = (u64{count_high} << 32) | count_low;
    return count > compare ? count - compare : 0;
}

bool arm_idle_tick(HaltDeadline* idle)
{
    u32 frequency;
    asm volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(frequency));
    const auto arm = idle_arm(idle, IdleTimer::generic(frequency));
    if (arm.disarmed)
    {
        disarm_idle_tick();
        return true;
    }
    const auto compare = arm.compare();
    if (!arm.ticks || !compare)
    {
        return false;
    }
    asm volatile("mcrr p15, 2, %0, %1, c14\nmcr p15, 0, %2, c14, c2, 1\nisb"
                 :
                 : "r"(static_cast<u32>(compare)), "r"(static_cast<u32>(compare >> 32)), "r"(u32{1})
                 : "memory");
    return true;
}

void disarm_idle_tick()
{
    const u32 disable = 0;
    asm volatile("mcr p15, 0, %0, c14, c2, 1\nisb" ::"r"(disable) : "memory");
}
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__aarch64__)
u64 idle_tick_late()
{
    u64 compare, count;
    asm volatile("mrs %0, cntp_cval_el0" : "=r"(compare));
    asm volatile("isb; mrs %0, cntpct_el0" : "=r"(count) : : "memory");
    return count > compare ? count - compare : 0;
}

bool arm_idle_tick(HaltDeadline* idle)
{
    u64 frequency;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    // The boot path sets CNTVOFF to zero on the retained profile.
    const auto arm = idle_arm(idle, IdleTimer::generic(frequency));
    if (arm.disarmed)
    {
        disarm_idle_tick();
        return true;
    }
    const auto compare = arm.compare();
    if (!arm.ticks || !compare)
    {
        return false;
    }
    asm volatile("msr cntp_cval_el0, %0; msr cntp_ctl_el0, %1; isb" : : "r"(compare), "r"(u64{1}) : "memory");
    return true;
}

void disarm_idle_tick()
{
    asm volatile("msr cntp_ctl_el0, xzr; isb" : : : "memory");
}
#endif

#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__powerpc__) || defined(__PPC__))
using arch::ppc::timebase;
#endif

#if defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv)
// This hart's CLINT compare register uses the 10 MHz virt timebase. The native backend saves and restores it around
// each user entry; the wait leaves it at its maximum.
using arch::riscv::Clint;
using arch::riscv::mie_meie, arch::riscv::mie_msie, arch::riscv::mie_mtie;
#endif

void finish_idle_wait()
{
#if defined(OK_PLATFORM_IRQ_WAIT) || defined(OK_IRQ_WAIT_TIME_MODEL)
    smp::cpu_time[smp::current_cpu()].end_idle_wait();
#endif
}

bool halt_until_interrupt([[maybe_unused]] HaltDeadline* idle)
{
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || defined(__i386__))
    using arch::x86::Shot;
    auto& timer = arch::x86::pc_timer();
    const Shot shot{idle ? idle->target : Shot::never, idle ? Shot::never : Shot::slice};
    if (!timer.arm(shot, idle != nullptr) || !admit_halt(idle))
    {
        timer.cancel();
        return false;
    }
    begin_idle_wait(idle);
    asm volatile("sti; hlt; cli" : : : "memory");
    timer.cancel();
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__arm__) || defined(__aarch64__))
    // WFI wakes on a pending IRQ even with the IRQ mask set, so the kernel
    // waits masked and claims the interrupt from the GIC instead of taking it.
    // The timer is CPU 0's tick and a secondary CPU's local tick.
    if (!arm_idle_tick(idle))
    {
        return false;
    }
    if (!admit_halt(idle))
    {
        disarm_idle_tick();
        return false;
    }
    begin_idle_wait(idle);
    asm volatile("dsb sy\nwfi" : : : "memory");
    finish_idle_wait();
    smp::rcu_resume();
    const u32 acknowledge = PlatformIrqChip::claim();
    const u32 id = acknowledge & 0x3ff;
    disarm_idle_tick();
    if (id == PlatformIrqChip::spurious_id)
    {
        return true;
    }
    if (id < 16)
    {
        // An IPI. Its reasons are read only after the claim; the SGI's EOI
        // carries the source CPU bits of the full IAR value.
        asm volatile("dmb ish" : : : "memory");
        PlatformIrqChip::complete(acknowledge);
        static_cast<void>(smp::receive_ipi());
    }
    else if (id == PlatformIrqChip::timer_ppi && smp::current_cpu() != 0)
    {
        PlatformIrqChip::complete(acknowledge);
        smp::local_tick();
        ok_interrupt_wake();
    }
    else if (id == PlatformIrqChip::timer_ppi)
    {
        record_timer_latency(TimerWake::idle, idle_tick_late(), arch::clock_frequency());
        PlatformIrqChip::complete(acknowledge);
        ok_interrupt_tick();
    }
    else if (id >= 32 && id < 1020)
    {
        ok_interrupt_top_half(static_cast<IrqLine>(id));
    }
    else if (id < 1020)
    {
        PlatformIrqChip::complete(acknowledge);
    }
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv)
    // In M-mode WFI wakes when mip & mie is nonzero whatever mstatus.MIE says;
    // MIE stays clear, so nothing traps and the wait claims from the PLIC.
    const auto arm = idle_arm(idle, IdleTimer::clint());
    const u64 deadline = arm.disarmed ? ~u64{0} : arm.compare();
    if (!arm.disarmed && (!arm.ticks || !deadline))
    {
        return false;
    }
    uptr status;
    asm volatile("csrrc %0, mstatus, %1" : "=r"(status) : "r"(uptr{8}) : "memory");
    // Another CPU's IPI (machine software interrupt) also ends the wait.
    Clint::set_compare(deadline);
    if (!admit_halt(idle))
    {
        Clint::set_compare(~u64{0});
        asm volatile("csrs mstatus, %0" : : "r"(status & uptr{8}) : "memory");
        return false;
    }
    begin_idle_wait(idle);
    asm volatile("csrw mie, %0\nwfi\ncsrw mie, zero"
                 :
                 : "r"((arm.disarmed ? 0 : mie_mtie) | mie_meie | mie_msie)
                 : "memory");
    finish_idle_wait();
    smp::rcu_resume();
    uptr pending;
    asm volatile("csrr %0, mip" : "=r"(pending));
    Clint::set_compare(~u64{0});
    if (pending & mie_msie)
    {
        Clint::clear_software();
        static_cast<void>(smp::receive_ipi());
    }
    if (pending & mie_meie)
    {
        if (const u32 source = PlatformIrqChip::claim(); source != 0)
        {
            ok_interrupt_top_half(static_cast<IrqLine>(source));
        }
    }
    else if ((pending & mie_mtie) && smp::current_cpu() != 0)
    {
        // A secondary hart's timer is its local tick.
        smp::local_tick();
        ok_interrupt_wake();
    }
    else if (pending & mie_mtie)
    {
        const u64 now = Clint::time();
        record_timer_latency(TimerWake::idle, now > deadline ? now - deadline : 0, arch::clock_frequency());
        ok_interrupt_tick();
    }
    asm volatile("csrs mstatus, %0" : : "r"(status & uptr{8}) : "memory");
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__loongarch64)
    // IDLE wakes when ESTAT.IS & ECFG.LIE is nonzero whatever CRMD.IE says.
    // IE stays clear, so nothing traps and the wait claims from the EIOINTC.
    const auto saved = arch::ArchOperations::save_and_disable_interrupts();
    uptr frequency, ratio, index = 4;
    asm volatile("cpucfg %0, %1" : "=r"(frequency) : "r"(index));
    index = 5;
    asm volatile("cpucfg %0, %1" : "=r"(ratio) : "r"(index));
    const auto hz = (ratio >> 16) ? frequency * (ratio & 0xffff) / (ratio >> 16) : 100000000;
    const auto timer = IdleTimer::stable(hz);
    const auto arm = idle_arm(idle, timer);
    const auto deadline = arm.compare();
    if (!arm.disarmed && (!arm.ticks || !deadline))
    {
        arch::ArchOperations::restore_interrupts(saved);
        return false;
    }
    // CSRWR swaps, so each write goes through a scratch register.
    uptr sources = (arm.disarmed ? 0 : uptr{1} << 11) | PlatformIrqChip::hwi0;
    asm volatile("csrwr %0, 0x4" : "+r"(sources) : : "memory");
    const auto load = [](u32 count)
    {
        uptr compare = count | 1;
        asm volatile("csrwr %0, 0x41" : "+r"(compare) : : "memory");
    };
    bool sleep = true;
    if (!idle)
    {
        load(timer.watchdog);
    }
    else
    {
        sleep = (arm.disarmed || arm.countdown(timer, arch::detail::read_clock_counter, load)) && admit_halt(idle);
    }
    if (sleep)
    {
        begin_idle_wait(idle);
        asm volatile("dbar 0\nidle 0" : : : "memory");
        finish_idle_wait();
    }
    uptr estat;
    asm volatile("csrrd %0, 0x5" : "=r"(estat));
    uptr zero = 0, one = 1, timer_only = uptr{1} << 11;
    asm volatile("csrwr %0, 0x41" : "+r"(zero) : : "memory");
    asm volatile("csrwr %0, 0x44" : "+r"(one) : : "memory");
    asm volatile("csrwr %0, 0x4" : "+r"(timer_only) : : "memory");
    if (!sleep)
    {
        arch::ArchOperations::restore_interrupts(saved);
        return false;
    }
    if (estat & PlatformIrqChip::hwi0)
    {
        if (const u32 line = PlatformIrqChip::claim(); line < 256)
        {
            ok_interrupt_top_half(static_cast<IrqLine>(line));
        }
    }
    else if (!arm.disarmed && (estat & (uptr{1} << 11)))
    {
        uptr now;
        asm volatile("rdtime.d %0, $zero" : "=r"(now));
        record_timer_latency(TimerWake::idle, now > deadline ? now - deadline : 0, arch::clock_frequency());
        ok_interrupt_tick();
    }
    arch::ArchOperations::restore_interrupts(saved);
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__mips__)
    // WAIT on these pre-R6 cores wakes only for an interrupt it could take, so
    // ok_mips_idle enables IP2 (the 8259) and IP7 (CP0 timer) with Status.IE.
    // The exception vector recognizes the idle window and resumes after WAIT
    // with IE clear; the interrupt itself is claimed here.
    const auto timer = IdleTimer::malta(arch::clock_frequency());
    u32 compare;
    if (!idle)
    {
        compare = arch::mips::arm_compare(timer.watchdog);
    }
    else if (
        const auto arm = idle_arm(idle, timer);
        !arm.ticks || !arch::mips::try_arm_compare(static_cast<u32>(arm.origin), static_cast<u32>(arm.ticks), compare)
        || !admit_halt(idle)
    )
    {
        asm volatile("mtc0 %0, $11\n\tehb" : : "r"(u32{0}) : "memory");
        return false;
    }
    begin_idle_wait(idle);
    ok_mips_idle(0x8400);
    finish_idle_wait();
    u32 cause, now;
    asm volatile("mfc0 %0, $13" : "=r"(cause));
    asm volatile("mfc0 %0, $9" : "=r"(now));
    const u32 zero = 0;
    asm volatile("mtc0 %0, $11\n\tehb" : : "r"(zero) : "memory"); // Writing Compare clears IP7.
    if (cause & 0x400)
    {
        if (const u32 line = PlatformIrqChip::poll(); line < 16)
        {
            ok_interrupt_top_half(static_cast<IrqLine>(line));
        }
    }
    else if (cause & 0x8000)
    {
        // Count wraps; the expiry is less than one wrap behind.
        record_timer_latency(TimerWake::idle, now - compare, arch::clock_frequency());
        ok_interrupt_tick();
    }
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__powerpc__) || defined(__PPC__))
    // e500 dozes on MSR[WE] with HID0[DOZE]; QEMU's BookE model wakes only for
    // an interrupt MSR[EE] admits, so ok_ppc_idle sets EE for the window and the
    // vector returns past it with EE clear. The wait then claims from the MPIC.
    constexpr auto timer = IdleTimer::booke();
    const auto arm = idle_arm(idle, timer);
    if (!arm.ticks && !arm.disarmed)
    {
        return false;
    }
    u32 msr, hid0, tcr;
    asm volatile("mfmsr %0" : "=r"(msr));
    asm volatile("mfspr %0, 1008" : "=r"(hid0));
    asm volatile("mfspr %0, 340" : "=r"(tcr));
    const u32 doze = hid0 | 0x00800000u, dis = 0x08000000;
    asm volatile("mtspr 1008, %0\n\tisync" : : "r"(doze) : "memory");
    if (arm.disarmed)
    {
        asm volatile("mtspr 340, %0\n\tisync" : : "r"(u32{0}) : "memory");
    }
    else
    {
        arch::ppc::enable_decrementer();
    }
    u64 deadline = arm.origin + arm.ticks;
    if (!idle)
    {
        deadline = arch::ppc::arm_decrementer(timer.watchdog);
    }
    else if ((!arm.disarmed && !arm.countdown(timer, timebase, arch::ppc::load_decrementer)) || !admit_halt(idle))
    {
        asm volatile("mtspr 340, %0\n\tmtspr 336, %1\n\tmtspr 1008, %2\n\tisync"
                     :
                     : "r"(tcr), "r"(dis), "r"(hid0)
                     : "memory");
        return false;
    }
    begin_idle_wait(idle);
    ok_ppc_idle(msr | 0x8000u | 0x00040000u);
    finish_idle_wait();
    u32 tsr;
    asm volatile("mfspr %0, 336" : "=r"(tsr));
    asm volatile("mtspr 340, %0\n\tmtspr 336, %1\n\tmtspr 1008, %2\n\tisync"
                 :
                 : "r"(tcr), "r"(dis), "r"(hid0)
                 : "memory");
    if (const u32 vector = PlatformIrqChip::claim(); vector < 256)
    {
        ok_interrupt_top_half(static_cast<IrqLine>(vector));
    }
    else if (!arm.disarmed && (tsr & dis))
    {
        const u64 now = timebase();
        record_timer_latency(TimerWake::idle, now > deadline ? now - deadline : 0, arch::clock_frequency());
        ok_interrupt_tick();
    }
#elif defined(OK_IRQ_WAIT_TIME_MODEL)
    model_wait(WaitStage::armed);
    if (!admit_halt(idle))
    {
        return false;
    }
    model_wait(WaitStage::admitted);
#endif
    return true;
}

} // namespace

// Boot CPU, once, after secondary bring-up: the controller is initialized for
// every CPU then online.
Status start_platform_irqs()
{
    if (retired.load(std::memory_order_acquire))
    {
        return Status::denied("shutdown retired platform interrupts");
    }
    if (started.load(std::memory_order_relaxed))
    {
        return Status::success();
    }
    if (auto status = chip.initialize(); !status.ok())
    {
        return status;
    }
    started.store(true, std::memory_order_release);
    if (ok_platform_bind_irqs != nullptr)
    {
        return ok_platform_bind_irqs();
    }
    return Status::success();
}

Status retire_platform_irqs()
{
    if (smp::current_cpu() != 0 || smp::online_mask() != 1 || router.running())
    {
        return Status::busy("shutdown still has remote CPUs or running IRQ handlers");
    }
    retired.store(true, std::memory_order_release);
    return {};
}

bool platform_irqs_started()
{
    return !retired.load(std::memory_order_acquire) && started.load(std::memory_order_acquire);
}

bool platform_irqs_supported()
{
#if defined(OK_PLATFORM_IRQ_WAIT)
    return true;
#elif defined(OK_IRQ_WAIT_TIME_MODEL)
    return model_wait != nullptr;
#else
    return false;
#endif
}

namespace
{
Status bind_line(
    IrqLine line,
    IrqTrigger trigger,
    IrqHandler handler,
    void* context,
    uptr callback = 0,
    const void* binding = nullptr
)
{
    if (!platform_irqs_started())
    {
        return Status::not_initialized("platform interrupts are not started");
    }
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || defined(__i386__))
    if (line >= 32)
    {
        return Status::denied("reserved local APIC vector");
    }
#endif
    return router.bind(line, trigger, handler, context, spread_target(line, ~u32{0}), callback, binding);
}

} // namespace

Result<Message> pci_message([[maybe_unused]] const boot::PciHost& host, [[maybe_unused]] usize index)
{
#if defined(OK_PLATFORM_IRQ_WAIT)
    bool apic = false;
    u32 typer = 0;
#if defined(__x86_64__) || defined(__i386__)
    apic = arch::x86::local_hz != 0;
#elif defined(__aarch64__) || defined(__arm__)
    if (host.v2m && host.v2m < 0x10000000 && !(host.v2m & 4095))
    {
        typer = *reinterpret_cast<volatile u32*>(static_cast<uptr>(host.v2m) + 8);
    }
#endif
    return controller_message<arch::configured_architecture()>(index, apic, host.v2m, typer);
#else
    return Status::unsupported("hosted interrupt model");
#endif
}

Status bind_pci_irq(
    PlatformLine source,
    smp::CpuId cpu,
    IrqHandler handler,
    void* data,
    MessageTarget* message,
    u32 generation
)
{
    if (!platform_irqs_started())
    {
        return Status::not_initialized("PCI needs platform interrupts");
    }
    if (!smp::check_class_wait("PCI IRQ attachment may need to undo a binding"))
    {
        return Status::denied("cannot bind PCI IRQ in this context");
    }
    if (auto status =
            router.bind(source.line, source.trigger, handler, data, cpu, 0, message, message != nullptr, generation);
        !status)
    {
        return status;
    }
    if (message)
    {
        if (auto status = retarget_platform_irq(source.line, cpu); !status)
        {
            static_cast<void>(router.unbind(source.line, handler, data, message));
            return status;
        }
    }
    return {};
}

Status unbind_pci_irq(IrqLine line, IrqHandler handler, void* context, MessageTarget* message)
{
    return router.unbind(line, handler, context, message);
}

Status bind_platform_irq(IrqLine line, IrqTrigger trigger, IrqHandler handler, void* context)
{
    if (!smp::require_bkl("bind_platform_irq"))
    {
        return Status::denied("IRQ attachment requires the kernel lock");
    }
    return bind_line(line, trigger, handler, context);
}

bool DeviceBinding::serialized() const
{
    if (kind_ == DeviceWait::audio)
    {
        // Boot and unattached teardown hold the BKL. Playback runs outside it.
        return audio::service_gate.owned_by_current_cpu() || smp::require_bkl("audio IRQ binding");
    }
    if (kind_ == DeviceWait::transmit)
    {
        return net::service_gate.owned_by_current_cpu();
    }
    // Only DeviceIrq<Kind> constructs a binding with that kind.
    const auto& gate = kind_ == DeviceWait::block ? static_cast<const DeviceIrq<DeviceWait::block>&>(*this).gate_
                                                  : static_cast<const DeviceIrq<DeviceWait::entropy>&>(*this).gate_;
    return gate.owned_by_current_cpu();
}

Status bind_device_irq(DeviceBinding& binding, IrqLine line, IrqTrigger trigger)
{
    if (!binding.serialized())
    {
        return Status::denied("IRQ attachment requires the device gate");
    }
    if (binding.bound_)
    {
        return Status::already_exists("device already has an IRQ");
    }
    binding.line_ = line;
    auto status = bind_line(line, trigger, binding.handler_, binding.device_, 0, &binding);
    binding.bound_ = status.ok();
    if (status)
    {
        binding.progress_ = &line_events[line];
    }
    return status;
}

Status poll_device_irq(DeviceBinding& binding, IrqPoll poll)
{
    if (!router.polling_here(binding.line_, &binding))
    {
        return Status::denied("poll requires the bound handler");
    }
    if (!poll.notify || !poll.one || !poll.pending || !poll.budget || !poll.duration_ns)
    {
        return Status::invalid_argument("invalid IRQ poll");
    }
#if defined(OK_PLATFORM_IRQ_WAIT) || defined(OK_IRQ_WAIT_TIME_MODEL)
    constexpr usize max_records = 256;
    constexpr u64 max_ns = 1'000'000;
    const auto start = arch::monotonic_nanoseconds();
    if (!start)
    {
        return start.status();
    }
    const auto duration = poll.duration_ns < max_ns ? poll.duration_ns : max_ns;
    auto* device = binding.device_;
    poll.notify(device, false);
    for (usize work = 0; work < poll.budget && work < max_records; ++work)
    {
        // Even suppression and its MMIO flush may consume the time budget.
        if (work)
        {
            const auto now = arch::monotonic_nanoseconds();
            if (!now || now.value() - start.value() >= duration)
            {
                break;
            }
        }
        if (!poll.one(device))
        {
            break;
        }
    }
    if (!poll.pending(device))
    {
        poll.notify(device, true);
        // A completion while notifications were off need not raise an edge.
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (!poll.pending(device))
        {
            return {};
        }
        poll.notify(device, false);
    }
    return router.defer(binding.line_, &binding);
#else
    return Status::unsupported("IRQ polling requires a clock");
#endif
}

Status unbind_device_irq(DeviceBinding& binding)
{
    if (binding.bound_ && router.running_here(binding.line_))
    {
        return Status::busy("local IRQ snapshot");
    }
    if (!binding.serialized())
    {
        return Status::denied("IRQ removal requires the device gate");
    }
    if (!binding.bound_)
    {
        return Status::not_found("device has no IRQ");
    }
    if (binding.kind_ == DeviceWait::audio)
    {
        // A stuck remote handler must keep its module pin even without a clock.
        const smp::SpinningScope spinning;
        for (u32 attempt = 0; attempt < 65536; ++attempt)
        {
            auto status = router.unbind(binding.line_, binding.handler_, binding.device_, &binding, true);
            if (status.code() != StatusCode::busy)
            {
                if (status)
                {
                    binding.bound_ = false;
                }
                return status;
            }
            smp::serve_while_spinning();
            arch::ArchOperations::spin_pause();
        }
        return Status::busy("device IRQ handler still active");
    }
    auto status = router.unbind(binding.line_, binding.handler_, binding.device_, &binding);
    if (status)
    {
        binding.bound_ = false;
    }
    return status;
}

Status unbind_platform_irq(IrqLine line, IrqHandler handler, void* context)
{
    return router.unbind(line, handler, context);
}

void InputIrq::invoke(void* context, IrqLine)
{
    auto& binding = *static_cast<InputIrq*>(context);
    binding.post(binding.handler_(binding));
}

Status InputIrq::install(IrqLine line, IrqTrigger trigger)
{
    if (!smp::require_bkl("bind_input_irq"))
    {
        return Status::denied("input attachment requires the kernel lock");
    }
    if (!handler_ || bound_ || auxiliary_)
    {
        return Status::invalid_argument("invalid input binding");
    }
    line_ = line;
    auto status = bind_line(line, trigger, invoke, this, reinterpret_cast<uptr>(handler_));
    bound_ = status.ok();
    return status;
}

Status bind_input_irq(InputIrq& binding, IrqLine line, IrqTrigger trigger, InputArm arm)
{
    if (auto status = binding.install(line, trigger); !status)
    {
        return status;
    }
    // Completions before notification enable need not raise a line.
    const InputArm::Lock::Guard guard(arm.lock);
    arm.enable(binding);
    std::atomic_thread_fence(std::memory_order_seq_cst);
    arm.harvest(binding);
    return {};
}

Status unbind_input_irq(InputIrq& binding)
{
    if (!smp::require_bkl("unbind_input_irq"))
    {
        return Status::denied("input removal requires the kernel lock");
    }
    if (!binding.bound_ || binding.auxiliary_)
    {
        return Status::not_found("input has no individual IRQ");
    }
    if (router.running_here(binding.line_))
    {
        return Status::busy("cannot remove an active input callback");
    }
    auto status = router.unbind(binding.line_, InputIrq::invoke, &binding);
    if (status)
    {
        binding.bound_ = false;
    }
    return status;
}

#if defined(__x86_64__) || defined(__i386__)
Status bind_ps2_irqs(Ps2Irqs& pair)
{
    const auto keys = isa_irq_line(1, IrqTrigger::edge);
    const auto mouse = isa_irq_line(12, IrqTrigger::edge);
    if (!keys)
    {
        return keys.status();
    }
    if (!mouse)
    {
        return mouse.status();
    }
    auto& a = pair.keyboard_;
    auto& b = pair.mouse_;
    if (!smp::require_bkl("bind_ps2_irqs") || !platform_irqs_started() || a.bound_ || b.bound_ || !a.handler_)
    {
        return Status::denied("paired IRQ installation is unavailable");
    }
    a.line_ = keys.value().line;
    b.line_ = mouse.value().line;
    auto result = router.bind_pair(
        {a.line_, keys.value().trigger, &a, spread_target(a.line_, ~u32{0})},
        {b.line_, mouse.value().trigger, &b, spread_target(b.line_, ~u32{0})},
        InputIrq::invoke,
        reinterpret_cast<uptr>(a.handler_)
    );
    a.bound_ = b.bound_ = result.ok();
    return result;
}

Status unbind_ps2_irqs(Ps2Irqs& pair)
{
    auto& a = pair.keyboard_;
    auto& b = pair.mouse_;
    if (!smp::require_bkl("unbind_ps2_irqs") || !a.bound_ || !b.bound_)
    {
        return Status::denied("paired IRQ removal is unavailable");
    }
    auto result = router.unbind_pair(a.line_, &a, b.line_, &b);
    if (result)
    {
        a.bound_ = b.bound_ = false;
    }
    return result;
}
#endif

void InputIrq::post(InputCount count) const
{
    const auto [added, auxiliary] = count;
    const auto& binding = *this;
    if ((!added && !auxiliary) || !router.invoking(InputIrq::invoke, &binding))
    {
        return;
    }
    bool wake = false;
    {
        const SeatPostLock::Guard guard(seat_post_lock);
        u32 mask{};
        for (usize index = 0; index < seat_inputs.size(); ++index)
        {
            const auto* device = seat_inputs[index];
            if (device && ((added && device == &binding.device_) || (auxiliary && device == binding.auxiliary_)))
            {
                mask |= u32{1} << index;
            }
        }
        if (!mask)
        {
            return;
        }
        const auto previous = seat_work_pending.load(std::memory_order_relaxed);
        seat_work_pending.store(previous | mask, std::memory_order_release);
        smp::return_work[event_consumer].post_before_wake();
        wake = !previous && smp::current_cpu() != event_consumer;
    }
    if (wake)
    {
        smp::send_ipi(event_consumer, smp::ipi_device);
    }
}

namespace
{
usize drain_pending_irqs()
{
    if (retired.load(std::memory_order_acquire))
    {
        return 0;
    }
    // Bottom halves run on any CPU, with or without the kernel lock (spec 2,
    // WP7a): a line's handlers run on one CPU at a time (the router's running
    // flag) and take only ranks from `device` up.
    const usize serviced = router.drain(
        [](IrqLine line)
        {
            signal_event(line_events[line]);
            signal_event(housekeeping_event);
#if defined(OK_IRQ_WAIT_TIME_MODEL)
            if (model_completed)
            {
                model_completed(line);
            }
#endif
        },
        [](IrqLine line) { wake_waiters(smp::current_cpu(), line, false); }
    );
    if (serviced != 0)
    {
        bump(local_interrupts().serviced, serviced);
        smp::bkl_mark_work();
    }
    return serviced;
}
} // namespace

smp::CpuId platform_irq_target(IrqLine line)
{
    return router.target(line);
}

Status retarget_platform_irq(IrqLine line, smp::CpuId cpu)
{
    if (cpu >= smp::max_cpus || (smp::online_mask() & (u32{1} << cpu)) == 0)
    {
        return Status::invalid_argument("interrupt target CPU is not online");
    }
    return router.retarget(line, cpu);
}

namespace
{
// A device interrupt this CPU's controller interface accepted and has not
// handed to a top half yet. Only reads state; serve_local_interrupts() takes
// it.
[[nodiscard]] bool local_device_interrupt_accepted()
{
    if (!platform_irqs_started() || !secondary_device_lines())
    {
        return false;
    }
#if defined(OK_PLATFORM_IRQ_WAIT) && defined(__arm__) && defined(OK_ARCH_SMP_START)
    u32 status;
    asm volatile("mrc p15, 0, %0, c12, c1, 0" : "=r"(status));
    return (status & 0x80) != 0;
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__aarch64__)
    u64 status;
    asm volatile("mrs %0, isr_el1" : "=r"(status));
    return (status & 0x80) != 0;
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || (defined(__i386__) && defined(OK_ARCH_SMP_START)))
    return arch::x86::lapic::reg(arch::x86::lapic::request_32_63) != 0
           || arch::x86::lapic::reg(arch::x86::lapic::request_64_95) != 0;
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv) && (__riscv_xlen == 64 || defined(OK_ARCH_SMP_START))
    uptr pending;
    asm volatile("csrr %0, mip" : "=r"(pending));
    return (pending & mie_meie) != 0;
#else
    return false;
#endif
}
} // namespace

usize retarget_platform_irqs_away(smp::CpuId cpu)
{
    const u32 others = cpu < smp::max_cpus ? ~(u32{1} << cpu) : ~u32{0};
    const usize moved = router.retarget_away(cpu, [others](IrqLine line) { return spread_target(line, others); });
    // The lines no longer reach this CPU; what it accepted before the move
    // runs its top half here. Bounded: a line still routed here (no other
    // CPU online) may keep asserting.
    if (cpu == smp::current_cpu())
    {
        for (usize round = 0; round < 64 && local_device_interrupt_accepted(); ++round)
        {
            serve_local_interrupts();
        }
    }
    return moved;
}

void serve_local_interrupts()
{
    smp::rcu_checkpoint();
    if (!secondary_device_lines())
    {
        return;
    }
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__aarch64__) || (defined(__arm__) && defined(OK_ARCH_SMP_START)))
    // The interrupt status register shows a pending IRQ whatever the mask, without touching the
    // GIC; only then is the interrupt claimed. A few claims per call bound it.
    for (usize claims = 0; claims < 4; ++claims)
    {
#if defined(__arm__)
        u32 status;
        asm volatile("mrc p15, 0, %0, c12, c1, 0" : "=r"(status));
#else
        u64 status;
        asm volatile("mrs %0, isr_el1" : "=r"(status));
#endif
        if ((status & 0x80) == 0)
        {
            return;
        }
        const u32 acknowledge = PlatformIrqChip::claim();
        const u32 id = acknowledge & 0x3ff;
        if (id >= 1020)
        {
            return;
        }
        if (id < 16)
        {
            asm volatile("dmb ish" : : : "memory");
            PlatformIrqChip::complete(acknowledge);
            static_cast<void>(smp::receive_ipi());
        }
        else if (id >= 32 && platform_irqs_started())
        {
            ok_interrupt_top_half(static_cast<IrqLine>(id));
        }
        else
        {
            // A timer left running (it is disarmed outside waits and user
            // entries) or an unused PPI.
            if (id == PlatformIrqChip::timer_ppi)
            {
                disarm_idle_tick();
            }
            PlatformIrqChip::complete(acknowledge);
        }
    }
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || (defined(__i386__) && defined(OK_ARCH_SMP_START)))
    // The local APIC holds what is pending for this CPU; a one-instruction
    // interrupt window (STI's shadow covers the NOP) lets the kernel trap
    // take it: device lines, IPIs, the local timer, the tick on CPU 0.
    asm volatile("sti; nop; cli" : : : "memory");
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv) && (__riscv_xlen == 64 || defined(OK_ARCH_SMP_START))
    // mip shows the pending lines whatever mie and mstatus.MIE say.
    uptr pending;
    asm volatile("csrr %0, mip" : "=r"(pending));
    if (pending & mie_msie)
    {
        Clint::clear_software();
        static_cast<void>(smp::receive_ipi());
    }
    if ((pending & mie_meie) && platform_irqs_started())
    {
        if (const u32 source = PlatformIrqChip::claim(); source != 0)
        {
            ok_interrupt_top_half(static_cast<IrqLine>(source));
        }
    }
#endif
}

namespace
{
// A software backlog may keep every halt and user entry closed.
void serve_controller()
{
    if (!platform_irqs_started())
    {
        return;
    }
#if defined(OK_IRQ_WAIT_TIME_MODEL)
    if (model_controller)
    {
        model_controller();
    }
#endif
    if (secondary_device_lines())
    {
        serve_local_interrupts();
    }
    else if (smp::current_cpu() == 0)
    {
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__i386__) || defined(__x86_64__))
        asm volatile("sti; nop; cli" : : : "memory");
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__arm__)
        const u32 acknowledge = PlatformIrqChip::claim();
        const u32 id = acknowledge & 0x3ff;
        if (id >= 32 && id < 1020)
        {
            ok_interrupt_top_half(static_cast<IrqLine>(id));
        }
        else if (id < 32)
        {
            if (id == PlatformIrqChip::timer_ppi)
            {
                disarm_idle_tick();
            }
            PlatformIrqChip::complete(acknowledge);
        }
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv)
        if (const u32 source = PlatformIrqChip::claim())
        {
            ok_interrupt_top_half(static_cast<IrqLine>(source));
        }
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__loongarch64)
        if (const u32 line = PlatformIrqChip::claim(); line < 256)
        {
            ok_interrupt_top_half(static_cast<IrqLine>(line));
        }
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__mips__)
        u32 cause;
        asm volatile("mfc0 %0, $13" : "=r"(cause));
        if (cause & 0x400)
        {
            claim_platform_irq();
        }
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__powerpc__) || defined(__PPC__))
        claim_platform_irq();
#endif
    }
}
} // namespace

usize drain_platform_irqs()
{
    if (!platform_irq_pending())
    {
        return 0;
    }
    serve_controller();
    return drain_pending_irqs();
}

void service_slice_interrupts()
{
    serve_controller();
    if (platform_irq_pending())
    {
        static_cast<void>(drain_pending_irqs());
    }
}

void lock_kernel_serving_interrupts()
{
    // Only a CPU that may hold a line some kernel-lock holder waits for
    // needs to serve while it spins; lock() reports a self-deadlock.
    if (!secondary_device_lines() || smp::online_cpus() < 2 || smp::kernel_lock.owned_by_current_cpu())
    {
        smp::bkl_lock();
        return;
    }
    smp::require_class_wait("lock_kernel_serving_interrupts");
    if (smp::bkl_try_lock())
    {
        return;
    }
    const smp::SpinningScope spinning;
    do
    {
        serve_local_interrupts();
        arch::ArchOperations::spin_pause();
    } while (!smp::bkl_try_lock(true));
}

bool platform_irq_pending()
{
    return router.pending();
}

// Claims the controller's pending line from a user-mode interrupt trap on
// boards whose trap path does not claim it itself.
void claim_platform_irq()
{
#if defined(OK_PLATFORM_IRQ_WAIT) && defined(__mips__)
    if (!platform_irqs_started())
    {
        return;
    }
    if (const u32 line = PlatformIrqChip::poll(); line < 16)
    {
        ok_interrupt_top_half(static_cast<IrqLine>(line));
    }
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__powerpc__) || defined(__PPC__))
    if (!platform_irqs_started())
    {
        return;
    }
    if (const u32 vector = PlatformIrqChip::claim(); vector < 256)
    {
        ok_interrupt_top_half(static_cast<IrqLine>(vector));
    }
#endif
}

namespace
{
// `waits`: the line (waiting_value) or waiting_any a device waiter drains
// itself. Zero skips line subscription for idle and software-only waits.
bool wait_here(u32 waits, HaltDeadline* idle = nullptr)
{
    auto& self = local_interrupts();
    // Published before the pending check, against a top half on another CPU
    // that stores pending and then reads `waiting_line`. A wake that arrives
    // after the publication is an IPI still pending at this CPU's controller,
    // so the halt below takes it.
    self.woken.store(false, std::memory_order_relaxed);
    if (waits != 0)
    {
        self.waiting_line.store(waits, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
#if defined(OK_IRQ_WAIT_TIME_MODEL)
    model_wait(WaitStage::published);
#endif
    // Only legacy waits lack a completion notification.
    if (router.pending() || (waits != 0 && !idle && router.running())
        || (idle && idle->loop && smp::current_cpu() == event_consumer
            && seat_work_pending.load(std::memory_order_acquire)))
    {
        self.waiting_line.store(0, std::memory_order_relaxed);
        return true;
    }
    bump(self.waits);
    // A tick, a top half or an IPI sets the flag; any other wake (an NMI, a
    // spurious claim) halts again rather than returning with nothing to do.
    while (!self.woken.load(std::memory_order_relaxed))
    {
        if (idle && idle->loop
            && (!sched::idle_window.valid() || smp::return_work[smp::current_cpu()].pending() || router.pending()
                || events_posted()))
        {
            break;
        }
        if (!smp::rcu_enter(smp::RcuMode::idle))
        {
            self.waiting_line.store(0, std::memory_order_relaxed);
            return false;
        }
        const bool halted = halt_until_interrupt(idle);
        finish_idle_wait(); // Also covers a spurious wake.
        smp::rcu_resume();
        if (!halted)
        {
            break;
        }
    }
    self.waiting_line.store(0, std::memory_order_relaxed);
    return true;
}

bool wait_device(u32 waits, HaltDeadline* deadline = nullptr)
{
    // A device wait never holds a spin lock (I2).
    if (!smp::check_class_wait("device wait under a spin lock"))
    {
        return false;
    }
    // A free syscall waits like a kernel-lock holder and drains its bottom
    // halves itself (WP7a).
    // A software signal needs only an IPI. A device needs a CPU serving its line.
    if (!platform_irqs_started() || !platform_irqs_supported()
        || (waits && smp::current_cpu() != 0 && !secondary_device_lines()))
    {
        return false;
    }
    // A halt that keeps the kernel lock is a wait, not kernel work.
    const smp::SpinningScope spinning;
    return wait_here(waits, deadline);
}
} // namespace

bool wait_for_interrupt()
{
    return wait_device(waiting_any);
}

bool wait_for_line(IrqLine line)
{
    return wait_device(line < max_irq_lines ? waiting_value(line) : waiting_any);
}

bool wait_for_event(EventSequence& event, usize expected, u64 deadline, IrqLine line)
{
    if (smp::current_cpu() >= smp::max_cpus)
    {
        return false;
    }
#if defined(OK_PLATFORM_IRQ_WAIT) || defined(OK_IRQ_WAIT_TIME_MODEL)
    if (!arch::monotonic_nanoseconds())
    {
        return false;
    }
#endif
    const auto saved = smp::KernelInterruptMask::save_and_disable_interrupts();
    bool result;
    {
        const EventWait subscription(event, expected);
        HaltDeadline halt{{deadline}, subscription, false};
        const auto waits = line == software_event ? 0 : line < max_irq_lines ? waiting_value(line) : waiting_any;
        result = wait_device(waits, &halt);
    }
    smp::KernelInterruptMask::restore_interrupts(saved);
    return result;
}

bool idle_until_interrupt(u64 deadline)
{
    if (!platform_irqs_started() || !platform_irqs_supported())
    {
        return false;
    }
    if (!smp::return_work[smp::current_cpu()].try_idle())
    {
        return false;
    }
    const EventWait event(housekeeping_event, housekeeping_sample);
    HaltDeadline idle{{deadline}, event, true};
    return wait_here(0, &idle);
}

usize platform_irq_delivered(IrqLine line)
{
    return router.delivered(line);
}

bool platform_irq_bound(IrqLine line)
{
    return router.bound(line);
}

usize platform_irq_handlers_within(uptr begin, usize size, u32 exiting)
{
    return router.handlers_within(begin, size, exiting);
}

Result<PlatformLine> virtio_mmio_line(usize slot)
{
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__arm__) || defined(__aarch64__))
    // 32 transports at 0x0a000000 + 0x200 * slot on SPIs 16..47 (IDs 48..79),
    // rising edge in the board's device tree.
    if (slot < 32)
    {
        return PlatformLine{static_cast<IrqLine>(48 + slot), IrqTrigger::edge};
    }
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__riscv)
    // 8 transports at 0x10001000 + 0x1000 * slot on PLIC sources 1..8.
    if (slot < 8)
    {
        return PlatformLine{static_cast<IrqLine>(1 + slot), IrqTrigger::level};
    }
#else
    static_cast<void>(slot);
#endif
    return Status::not_found("no virtio-mmio interrupt line for this transport");
}

Result<PlatformLine> pci_intx_line(u8 device, u8 pin, u8 interrupt_line)
{
    if (pin < 1 || pin > 4 || device >= 32)
    {
        return Status::invalid_argument("PCI interrupt pin or device out of range");
    }
    const unsigned intx = pin - 1u;
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || defined(__i386__))
    // SeaBIOS routes the PIIX3 PIRQs and records the ISA IRQ in 0x3c; through
    // the I/O APIC that IRQ arrives on the GSI its override names.
    static_cast<void>(device);
    static_cast<void>(intx);
    if (interrupt_line == 0 || interrupt_line >= 16 || interrupt_line == 2)
    {
        return Status::not_found("firmware left the PCI interrupt line unrouted");
    }
#if defined(__x86_64__) || defined(OK_ARCH_SMP_START)
    if (arch::x86::ioapic::active())
    {
        // A PCI interrupt is level-triggered unless an override says the bus
        // delivers it otherwise.
        const auto wiring = arch::x86::ioapic::firmware.isa_irq(interrupt_line);
        const bool level = wiring.level || !arch::x86::ioapic::firmware.overridden[interrupt_line];
        return PlatformLine{static_cast<IrqLine>(wiring.gsi), level ? IrqTrigger::level : IrqTrigger::edge};
    }
#endif
    return PlatformLine{interrupt_line, IrqTrigger::level};
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__arm__) || defined(__aarch64__) || defined(__riscv))
    static_cast<void>(interrupt_line);
    static_cast<void>(intx);
    if (const auto* h = boot::pci_hosts.find(0, 0))
    {
        if (const auto* route = h->route(0, device, 0, pin))
        {
            return PlatformLine{route->line, route->edge ? IrqTrigger::edge : IrqTrigger::level};
        }
    }
    return Status::not_found("PCI pin absent from firmware interrupt map");
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__loongarch64)
    // GPEX swizzles INTx onto PCH-PIC inputs 16..19.
    static_cast<void>(interrupt_line);
    return PlatformLine{static_cast<IrqLine>(16 + (device + intx) % 4), IrqTrigger::level};
#elif defined(OK_PLATFORM_IRQ_WAIT) && defined(__mips__)
    // Malta: slots 18..21 swizzle, the onboard devices have fixed PIRQs, and
    // any other slot uses its pin. The -kernel bootloader routes PIIX4 PIRQ
    // A..D to 8259 lines 10, 10, 11, 11.
    static_cast<void>(interrupt_line);
    unsigned pirq = intx;
    if (device == 10)
    {
        pirq = 3;
    }
    else if (device == 11)
    {
        pirq = 1;
    }
    else if (device == 12)
    {
        pirq = 2;
    }
    else if (device >= 18 && device <= 21)
    {
        pirq = ((device - 18u) + intx) & 3u;
    }
    constexpr IrqLine routed[4] = {10, 10, 11, 11};
    return PlatformLine{routed[pirq], IrqTrigger::level};
#elif defined(OK_PLATFORM_IRQ_WAIT) && (defined(__powerpc__) || defined(__PPC__))
    // ppce500: (slot + pin) % 4 onto MPIC external sources 1..4.
    static_cast<void>(interrupt_line);
    return PlatformLine{static_cast<IrqLine>(1 + (device + intx) % 4), IrqTrigger::level};
#else
    static_cast<void>(device);
    static_cast<void>(intx);
    static_cast<void>(interrupt_line);
    return Status::not_found("no PCI interrupt routing on this platform");
#endif
}

#if defined(__x86_64__) || defined(__i386__)
Result<PlatformLine> isa_irq_line(u8 irq, IrqTrigger trigger)
{
    if (irq >= 16 || irq == 0 || irq == 2)
    {
        return Status::invalid_argument("ISA IRQ is the tick, the cascade or out of range");
    }
#if defined(OK_PLATFORM_IRQ_WAIT) && (defined(__x86_64__) || (defined(__i386__) && defined(OK_ARCH_SMP_START)))
    if (arch::x86::ioapic::active())
    {
        const auto& firmware = arch::x86::ioapic::firmware;
        const auto wiring = firmware.isa_irq(irq);
        if (firmware.overridden[irq])
        {
            trigger = wiring.level ? IrqTrigger::level : IrqTrigger::edge;
        }
        return PlatformLine{static_cast<IrqLine>(wiring.gsi), trigger};
    }
#endif
    return PlatformLine{irq, trigger};
}
#endif

namespace
{
// Driver activation and readiness are shared. Each CPU counts its own work.
constinit std::array<std::atomic<bool>, event_source_count> driven{};
constinit std::array<std::atomic<bool>, event_source_count> posted{};
} // namespace

void drive_events(EventSource source)
{
    driven[static_cast<usize>(source)].store(true, std::memory_order_release);
}

// An undriven source is polled on every pass anyway; a consumer's repost (a
// receive budget that stopped short) still keeps the loop from idling until
// the next pass. Only a driven source's posts are counted. The post that
// finds the source idle, made on another CPU, sends the consumer an IPI: one
// for a burst, and an idle wait the consumer enters later still sees it
// pending at its controller.
void post_event(EventSource source)
{
    const auto index = static_cast<usize>(source);
    if (event_driven(source))
    {
        local_interrupts().events[index].posted.increment();
    }
    const bool wake = !posted[index].exchange(true, std::memory_order_acq_rel);
    smp::return_work[event_consumer].post_before_wake();
    if (wake && smp::current_cpu() != event_consumer)
    {
        smp::send_ipi(event_consumer, smp::ipi_device);
    }
}

bool take_event(EventSource source)
{
    const auto index = static_cast<usize>(source);
    // Acquire a racing first post before deciding whether the source is driven.
    const bool pending = posted[index].exchange(false, std::memory_order_acq_rel);
    if (!event_driven(source))
    {
        local_interrupts().events[index].polled.increment();
        return true;
    }
    if (!pending)
    {
        return false;
    }
    local_interrupts().events[index].served.increment();
    return true;
}

void discard_event(EventSource source)
{
    posted[static_cast<usize>(source)].store(false, std::memory_order_relaxed);
}

bool event_driven(EventSource source)
{
    return driven[static_cast<usize>(source)].load(std::memory_order_acquire);
}

bool events_posted()
{
    if (seat_work_pending.load(std::memory_order_acquire))
    {
        return true;
    }
    for (usize index = 0; index < event_source_count; ++index)
    {
        if (posted[index].load(std::memory_order_acquire))
        {
            return true;
        }
    }
    return false;
}

sched::WakeSource event_wake_source(EventSource source)
{
    return event_driven(source) ? sched::WakeSource::interrupt : sched::WakeSource::poll;
}

EventStatistics event_statistics(EventSource source)
{
    EventStatistics result{};
    for (const auto& cpu : cpu_interrupts)
    {
        const auto& counts = cpu.events[static_cast<usize>(source)];
        result.posted += counts.posted.read();
        result.served += counts.served.read();
        result.polled += counts.polled.read();
    }
    result.driven = event_driven(source);
    return result;
}

namespace
{
// Timer latency is recorded by CPU 0's tick paths only. Device waits are
// counted per CPU by the waiting driver, under the kernel lock or inside a
// section, and summed on read.
constinit std::array<time::LatencyHistogram, 2> timer_latencies{};
using TimerLock = smp::RankedSpinLock<smp::LockRank::irq_router>;
constinit TimerLock timer_lock{};

struct alignas(64) CpuDeviceWaits
{
    std::array<std::atomic<usize>, device_wait_count> interrupt{};
    std::array<std::atomic<usize>, device_wait_count> polled{};
};

constinit std::array<CpuDeviceWaits, smp::max_cpus> device_waits{};
} // namespace

void record_timer_latency(TimerWake wake, u64 late, u64 frequency)
{
    const auto ns = time::ticks_to_nanoseconds(late, frequency);
    const TimerLock::Guard guard(timer_lock);
    timer_latencies[static_cast<usize>(wake)].record(ns);
}

time::LatencyHistogram timer_latency(TimerWake wake)
{
    const TimerLock::Guard guard(timer_lock);
    return timer_latencies[static_cast<usize>(wake)];
}

void count_device_wait(DeviceCompletion& completion)
{
    if (completion.counted_)
    {
        return;
    }
    completion.counted_ = true;
    const auto index = static_cast<usize>(completion.binding_.kind());
    const auto cpu = smp::current_cpu();
    if (index >= device_wait_count || cpu >= smp::max_cpus)
    {
        return;
    }
    auto& waits = device_waits[cpu];
    // Shutdown retains bindings, but a final FLUSH can only poll.
    const bool driven = completion.driven_ && !retired.load(std::memory_order_acquire);
    bump(driven ? waits.interrupt[index] : waits.polled[index]);
}

DeviceWaitStatistics device_wait_statistics(DeviceWait device)
{
    const auto index = static_cast<usize>(device);
    DeviceWaitStatistics result{};
    if (index >= device_wait_count)
    {
        return result;
    }
    for (const auto& waits : device_waits)
    {
        result.interrupt += waits.interrupt[index].load(std::memory_order_relaxed);
        result.polled += waits.polled[index].load(std::memory_order_relaxed);
    }
    return result;
}

IrqStatistics platform_irq_cpu_statistics(smp::CpuId cpu)
{
    if (cpu >= smp::max_cpus)
    {
        return {};
    }
    const auto& record = cpu_interrupts[cpu];
    return {
        .waits = record.waits.load(std::memory_order_relaxed),
        .ticks = record.ticks.load(std::memory_order_relaxed),
        .delivered = record.delivered.load(std::memory_order_relaxed),
        .serviced = record.serviced.load(std::memory_order_relaxed),
    };
}

IrqStatistics platform_irq_statistics()
{
    IrqStatistics result{};
    for (smp::CpuId cpu = 0; cpu < smp::max_cpus; ++cpu)
    {
        const auto share = platform_irq_cpu_statistics(cpu);
        result.waits += share.waits;
        result.ticks += share.ticks;
        result.delivered += share.delivered;
        result.serviced += share.serviced;
    }
    result.spurious = router.spurious();
    result.controller_errors = router.controller_errors();
    return result;
}

} // namespace ok::interrupt

// The current CPU took `line`: its top half runs here, this CPU's wait ends,
// and other CPUs waiting in wait_for_interrupt() are sent an IPI.
extern "C" void ok_interrupt_top_half(ok::interrupt::IrqLine line)
{
    ok::interrupt::finish_idle_wait();
    using namespace ok::interrupt;
    // Top halves take only ranks from irq_router up (top_half_asserts).
    const ok::smp::TopHalfScope top_half;
    const bool pending = router.top_half(line);
    auto& self = local_interrupts();
    bump(self.delivered);
    self.woken.store(true, std::memory_order_relaxed);
    if (pending)
    {
        ok::smp::return_work[0].post();
        wake_waiters(ok::smp::current_cpu(), line, true);
    }
}

extern "C" void ok_interrupt_tick()
{
    ok::interrupt::finish_idle_wait();
    auto& self = ok::interrupt::local_interrupts();
    ok::interrupt::bump(self.ticks);
    ok::smp::return_work[0].post();
    self.woken.store(true, std::memory_order_relaxed);
}

extern "C" void ok_interrupt_wake()
{
    ok::interrupt::finish_idle_wait();
    ok::interrupt::local_interrupts().woken.store(true, std::memory_order_relaxed);
}
