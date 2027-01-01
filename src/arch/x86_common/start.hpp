#pragma once

#if defined(__i386__)
#include "../i386/cpu_local.hpp"
#else
#include "../x86_64/cpu_local.hpp"
#endif

#include "../x86_64/ioapic.hpp"
#include "../x86_64/lapic.hpp"
#include "../x86_64/tsc_sync.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/direct.hpp"
#include "ok/arch/smp.hpp"
#include "ok/boot/acpi.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/cpu.hpp"
#include "timer.hpp"

#include <atomic>
#include <cstddef>
#include <span>

extern "C"
{
    extern const ok::u8 ok_x86_smp_trampoline[];
    extern const ok::u8 ok_x86_smp_trampoline_parameters[];
    extern const ok::u8 ok_x86_smp_trampoline_end[];
    [[noreturn]] void ok_x86_smp_secondary_entry(ok::smp::CpuId cpu);
    void ok_platform_console_write_char(char value) __attribute__((weak));
}

namespace ok::arch::smp
{
namespace
{
namespace lapic = x86::lapic;
namespace tsc = x86::tsc;

// The boot loader's dead bounce buffer: the first MiB is never allocated, and
// the E820 table at 0x5000 ends below it.
constexpr uptr trampoline_base = 0x8000;
constexpr u32 delivery_init_assert = 0xc500;
constexpr u32 delivery_init_deassert = 0x8500;
constexpr u32 delivery_startup = 0x0600;
constexpr u32 delivery_fixed = 0x4000;

// smp.S's parameter block.
struct TrampolineParameters
{
    u64 arrived;
    u64 cr0;
    u64 cr3;
    u64 cr4;
    u64 entry;
    u64 apic_id; // The started CPU's initial APIC id + 1, checked before stack and cpu are used.
    u64 stack;
    u64 cpu;
    u64 kernel_root;
};

u64 read_msr(u32 index)
{
    u32 low, high;
    asm volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(index));
    return (u64{high} << 32) | low;
}

void write_msr(u32 index, u64 value)
{
    asm volatile("wrmsr" : : "c"(index), "a"(static_cast<u32>(value)), "d"(static_cast<u32>(value >> 32)) : "memory");
}

u64 read_tsc()
{
    u32 low, high;
    asm volatile("rdtsc" : "=a"(low), "=d"(high) : : "memory");
    return (u64{high} << 32) | low;
}

void outw(u16 port, u16 value)
{
    asm volatile("outw %0, %1" : : "a"(value), "Nd"(port) : "memory");
}

u8 inb(u16 port)
{
    u8 value;
    asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
    return value;
}

// Busy-waits on the boot CPU's calibrated TSC.
void delay_ns(u64 nanoseconds)
{
    const u64 cycles = clock_frequency() / 1000 * nanoseconds / 1'000'000 + 1;
    const u64 start = read_tsc();
    while (read_tsc() - start < cycles)
    {
        ArchOperations::spin_pause();
    }
}

// QEMU's FW_CFG_NB_CPUS, or 0 without fw_cfg.
u16 fw_cfg_cpu_count()
{
    outw(0x510, 0x0000);
    if (inb(0x511) != 'Q' || inb(0x511) != 'E' || inb(0x511) != 'M' || inb(0x511) != 'U')
    {
        return 0;
    }
    outw(0x510, 0x0005);
    const u16 low = inb(0x511);
    return static_cast<u16>(low | (u16{inb(0x511)} << 8));
}

void send_icr(u64 apic_id, u32 command)
{
    while ((lapic::reg(lapic::icr_low) & lapic::delivery_pending) != 0)
    {
        ArchOperations::spin_pause();
    }
    lapic::reg(lapic::icr_high) = static_cast<u32>(apic_id) << 24;
    lapic::reg(lapic::icr_low) = command;
    while ((lapic::reg(lapic::icr_low) & lapic::delivery_pending) != 0)
    {
        ArchOperations::spin_pause();
    }
}

// TSC synchronization. Each starting CPU answers the boot CPU's commands over
// its own channel before it enters ok_smp_secondary_main; the boot CPU
// measures the offset and corrects it (tsc_sync.hpp decides how). A CPU whose
// clock cannot be verified is not admitted: it parks before it reads the
// clock, so its counter never moves the shared clock's floor.
constexpr u32 msr_tsc_adjust = 0x3b;
constexpr u32 feature_tsc_adjust = 1u << 0; // CPUID.7.0:EBX[1]
constexpr u32 feature_invariant = 1u << 1;  // CPUID.80000007:EDX[8]
constexpr u32 skew_tsc = 1u << 2;           // the debug knob's IA32_TSC write took
constexpr u32 skew_software = 1u << 3;      // ...or its rewind went into the offset
constexpr u32 sync_ready = 1u << 31;
// As long as bring-up waits for a started CPU to come online.
constexpr u64 sync_ready_timeout_ns = 2'000'000'000;
constexpr u64 sync_answer_timeout_ns = 100'000'000;
constexpr u64 sync_slack_ns = 100;
// A tighter bound than this cannot be had (vCPU preemption, SMIs): the offset
// is unknown, not small.
constexpr u64 sync_max_error_ns = 50'000;

enum SyncOp : u32
{
    sync_sample = 1,
    sync_adjust = 2,
    sync_add_offset = 3,
};

// The boot CPU writes the first line, the starting CPU the second, so each
// round moves one line each way. One channel per CPU: a CPU the boot CPU gave
// up on gets an INIT, and the trampoline halts one that reads another CPU's
// parameters, so it can only write its own. The boot CPU posts a command only
// after the previous one's answer and abandons the CPU on silence, so a
// command and its argument are never rewritten while the CPU may still read
// them.
struct TscChannel
{
    alignas(64) std::atomic<u32> command{}; // sequence << 3 | SyncOp
    u64 argument{};                         // Published by command, consumed before answer.
    alignas(64) std::atomic<u32> ready{};   // sync_ready | features | skew_*
    std::atomic<u32> answer{};              // sequence << 1 | refused
    u64 reading{};                          // Published by answer, consumed before the next command.
};

constinit TscChannel tsc_channels[ok::smp::max_cpus]{};
u32 boot_tsc_features{};
// Boot CPU only: which CPUs the handshake ran for, and their verdicts.
u32 tsc_measured{};
tsc::Verdict tsc_verdicts[ok::smp::max_cpus]{};
// Boot CPU only: why the latest start() of each CPU failed (start_failure).
constinit std::string_view start_failures[ok::smp::max_cpus]{};

// The report token of an unsynced handshake: absent when the CPU never
// joined it, else from tsc::Failure.
[[nodiscard]] constexpr std::string_view unsynced_reason(bool joined, tsc::Failure failure) noexcept
{
    if (!joined)
    {
        return "tsc-absent";
    }
    switch (failure)
    {
        case tsc::Failure::silent:
            return "tsc-silent";
        case tsc::Failure::loose:
            return "tsc-loose";
        case tsc::Failure::refused:
            return "tsc-refused";
        case tsc::Failure::none:
        case tsc::Failure::uncorrected:
            break;
    }
    return "tsc-uncorrected";
}

static_assert(
    unsynced_reason(false, tsc::Failure::none) == "tsc-absent"
    && unsynced_reason(true, tsc::Failure::loose) == "tsc-loose"
);

u32 tsc_features() noexcept
{
    const auto cpuid = [](u32 leaf, u32& b, u32& d)
    {
        u32 a = leaf, c = 0;
        asm volatile("cpuid" : "+a"(a), "=b"(b), "+c"(c), "=d"(d));
        return a;
    };
    u32 b, d, features = 0;
    if (cpuid(0, b, d) >= 7)
    {
        cpuid(7, b, d);
        features |= (b & 2) != 0 ? feature_tsc_adjust : 0;
    }
    if (cpuid(0x80000000, b, d) >= 0x80000007)
    {
        cpuid(0x80000007, b, d);
        features |= (d & (1u << 8)) != 0 ? feature_invariant : 0;
    }
    return features;
}

u64 cycles_for(u64 nanoseconds) noexcept
{
    return clock_frequency() / 1000 * nanoseconds / 1'000'000 + 1;
}

// A handshake reading: the clock counter taken after every earlier load
// completed. LFENCE alone does not order RDTSC on AMD CPUs that leave it
// non-serializing (this kernel does not set DE_CFG[1]); MFENCE does, there
// and on Intel with the LFENCE that follows. Ordinary clock reads need no
// such fence: the shared floor orders them across CPUs.
u64 handshake_counter() noexcept
{
    asm volatile("mfence" : : : "memory");
    return execution::x86::clock_counter();
}

// The boot CPU's side of tsc::SyncLink.
class BootLink
{
public:
    BootLink(TscChannel& channel, bool can_adjust, u64 timeout) noexcept
        : channel_(channel)
        , can_adjust_(can_adjust)
        , timeout_(timeout)
    {
    }

    bool round(tsc::Round& round) noexcept
    {
        round.before = handshake_counter();
        if (post(sync_sample, 0) != tsc::Reply::done)
        {
            return false;
        }
        round.after = handshake_counter();
        round.remote = channel_.reading;
        return true;
    }

    [[nodiscard]] bool can_adjust() const noexcept
    {
        return can_adjust_;
    }

    tsc::Reply adjust(i64 delta) noexcept
    {
        return post(sync_adjust, static_cast<u64>(delta));
    }

    tsc::Reply add_offset(i64 offset) noexcept
    {
        return post(sync_add_offset, static_cast<u64>(offset));
    }

private:
    // Waits for the answer on the raw TSC: the boot CPU's offset is zero.
    tsc::Reply post(SyncOp op, u64 argument) noexcept
    {
        const u32 sequence = ++sequence_;
        channel_.argument = argument;
        channel_.command.store(sequence << 3 | op, std::memory_order_release);
        const u64 start = read_tsc();
        for (;;)
        {
            const u32 answer = channel_.answer.load(std::memory_order_acquire);
            if (answer >> 1 == sequence)
            {
                return (answer & 1) != 0 ? tsc::Reply::refused : tsc::Reply::done;
            }
            if (read_tsc() - start >= timeout_)
            {
                return tsc::Reply::silent;
            }
            ArchOperations::spin_pause();
        }
    }

    TscChannel& channel_;
    bool can_adjust_{};
    u64 timeout_{};
    u32 sequence_{};
};

static_assert(tsc::SyncLink<BootLink>);

void console(std::string_view text) noexcept
{
    if (ok_platform_console_write_char != nullptr)
    {
        for (const char value : text)
        {
            ok_platform_console_write_char(value);
        }
    }
}

void console_signed(i64 value) noexcept
{
    char digits[20];
    usize count = 0;
    u64 rest = tsc::magnitude(value);
    do
    {
        digits[count++] = static_cast<char>('0' + rest % 10);
        rest /= 10;
    } while (rest != 0);
    if (value < 0)
    {
        console("-");
    }
    while (count != 0)
    {
        console({&digits[--count], 1});
    }
}

// One line per started CPU, in TSC cycles: the first measurement, the
// corrections, the last measurement and what it was allowed beyond its bound.
// A CPU that never joined reports only its result.
void report_tsc(ok::smp::CpuId cpu, u32 features, const tsc::Outcome& outcome, const tsc::Policy& policy) noexcept
{
    console("OK_TSC_SYNC scope=hardware cpu=");
    console_signed(cpu);
    console(" result=");
    console(tsc::name(outcome.verdict));
    console((features & feature_invariant) != 0 ? " invariant=1" : " invariant=0");
    console((features & feature_tsc_adjust) != 0 ? " tsc_adjust=1" : " tsc_adjust=0");
#if defined(OK_X86_TSC_SKEW_TEST)
    console(" skew_test=");
    console((features & skew_tsc) != 0 ? "tsc" : (features & skew_software) != 0 ? "software" : "none");
#endif
    const auto field = [](std::string_view name, i64 value)
    {
        console(name);
        console_signed(value);
    };
    field(" slack=", static_cast<i64>(policy.slack));
    field(" max_error=", static_cast<i64>(policy.max_error));
    if (outcome.initial.valid())
    {
        field(" offset=", outcome.initial.offset);
        field(" error=", static_cast<i64>(outcome.initial.error));
    }
    field(" adjusted=", outcome.adjusted);
    field(" software=", outcome.offset);
    if (outcome.final.valid())
    {
        field(" residual=", outcome.final.offset);
        field(" residual_error=", static_cast<i64>(outcome.final.error));
        field(" tolerance=", static_cast<i64>(outcome.tolerance));
    }
    console("\n");
}

// A missing or late answer fails the start before admission.
tsc::Verdict synchronize_tsc(ok::smp::CpuId cpu) noexcept
{
    auto& channel = tsc_channels[cpu];
    const u64 timeout = cycles_for(sync_answer_timeout_ns);
    const u64 ready_timeout = cycles_for(sync_ready_timeout_ns);
    const tsc::Policy policy{
        .rounds = 64,
        .attempts = 16,
        .slack = cycles_for(sync_slack_ns),
        .max_error = cycles_for(sync_max_error_ns)
    };
    const u64 start = read_tsc();
    u32 ready = 0;
    while ((ready = channel.ready.load(std::memory_order_acquire)) == 0 && read_tsc() - start < ready_timeout)
    {
        ArchOperations::spin_pause();
    }
    tsc::Outcome outcome{};
    u32 features = ready;
    if (ready != 0)
    {
        features = ready & (boot_tsc_features | skew_tsc | skew_software); // what both CPUs have
        BootLink link{channel, (features & feature_tsc_adjust) != 0, timeout};
        outcome = tsc::synchronize(link, policy);
    }
    start_failures[cpu] =
        outcome.verdict == tsc::Verdict::unsynced ? unsynced_reason(ready != 0, outcome.failure) : std::string_view{};
    // One line per CPU: a hotplug restart repeats the handshake silently.
    if ((tsc_measured & (u32{1} << cpu)) == 0)
    {
        report_tsc(cpu, features, outcome, policy);
    }
    tsc_measured |= u32{1} << cpu;
    tsc_verdicts[cpu] = outcome.verdict;
    return outcome.verdict;
}

#if defined(OK_X86_TSC_SKEW_TEST)
// Debug knob: CPU 1 enters the handshake with its TSC rewound to 0x10 (where
// IA32_TSC_ADJUST exists, the write moves it too). A CPU that ignores the
// write (QEMU TCG does) gets the same rewind in its clock reads' offset.
// Returns which of the two happened.
u32 inject_skew(ok::smp::CpuId cpu) noexcept
{
    if (cpu != 1)
    {
        return 0;
    }
    constexpr u32 msr_tsc = 0x10;
    constexpr u64 rewound = 0x10;
    const u64 before = execution::x86::read_tsc_ordered();
    write_msr(msr_tsc, rewound);
    const u64 after = execution::x86::read_tsc_ordered();
    if (after < before / 2)
    {
        return skew_tsc;
    }
    execution::x86::this_cpu().tsc_offset = after - rewound;
    return skew_software;
}
#endif

// Answers carry measurements only. The requester decides admission.
void follow_tsc_sync(ok::smp::CpuId cpu) noexcept
{
    auto& channel = tsc_channels[cpu];
    auto& state = ok::smp::cpu_record(cpu).state;
    u32 features = tsc_features();
#if defined(OK_X86_TSC_SKEW_TEST)
    features |= inject_skew(cpu);
#endif
    channel.ready.store(sync_ready | features, std::memory_order_release);
    u32 seen = 0;
    while (state.load(std::memory_order_acquire) == static_cast<u8>(ok::smp::CpuState::starting))
    {
        const auto command = channel.command.load(std::memory_order_acquire);
        if (command >> 3 == seen)
        {
            ArchOperations::spin_pause();
            continue;
        }
        seen = command >> 3;
        bool refused = false;
        const auto argument = channel.argument;
        switch (command & 7)
        {
            case sync_sample:
                channel.reading = handshake_counter();
                break;
            case sync_adjust:
                // TSC_ADJUST moves the TSC by the same amount it changes by.
                if ((features & feature_tsc_adjust) != 0)
                {
                    write_msr(msr_tsc_adjust, read_msr(msr_tsc_adjust) + argument);
                }
                else
                {
                    refused = true;
                }
                break;
            case sync_add_offset:
                execution::x86::this_cpu().tsc_offset += argument;
                break;
            default:
                break;
        }
        channel.answer.store(seen << 1 | (refused ? 1u : 0u), std::memory_order_release);
    }
}

// Set before STARTUP and cleared by park or INIT.
constinit std::atomic<bool> released_cpus[ok::smp::max_cpus]{};

// Where a CPU the boot CPU did not admit, or one hotplug stopped, stays: no
// clock reads, no stack or record use; only INIT takes it out.
[[noreturn]] void park(ok::smp::CpuId cpu) noexcept
{
    released_cpus[cpu].store(false, std::memory_order_release);
    for (;;)
    {
        asm volatile("cli; hlt" : : : "memory");
    }
}

} // namespace

Status discover(boot::CpuTopologyMap& map)
{
    const auto up = [&](std::string_view reason)
    {
        map = {};
        map.count = 1;
        map.cpus[0] = {.hardware_id = current_hardware_id(), .enabled = true, .boot = true};
        map.boot_known = true;
        map.up_reason = reason;
        return Status::success();
    };
    const boot::PhysicalReader reader{&x86::firmware_window, nullptr};
    u64 rsdp = 0;
    if (!boot::find_acpi_rsdp(reader, rsdp))
    {
        return up("acpi-absent");
    }
    boot::CpuTopologyMap parsed{};
    boot::MadtInterrupts interrupts{};
    if (auto status = boot::parse_acpi_madt(reader, rsdp, parsed, &interrupts); !status)
    {
        return status;
    }
    // Only the xAPIC page boot.S maps can start and interrupt CPUs, and only
    // then can the interrupt service route through the I/O APIC, on
    // uniprocessor boots too.
    const bool xapic = parsed.local_apic_address == lapic::base && x86::mapped_apic();
    if (xapic)
    {
        x86::ioapic::firmware = interrupts;
        x86::ioapic::described = true;
    }
    if (parsed.method != boot::CpuStartMethod::x86_sipi)
    {
        return up(parsed.up_reason.empty() ? std::string_view{"single-cpu"} : parsed.up_reason);
    }
    if (!xapic)
    {
        return up("xapic-unavailable");
    }
    for (usize i = 0; i < parsed.count; ++i)
    {
        if (parsed.cpus[i].enabled && parsed.cpus[i].hardware_id > 0xfe)
        {
            return up("x2apic-id");
        }
    }
    // A sanity bound only: the MADT stays the description.
    if (const auto firmware = fw_cfg_cpu_count(); firmware != 0 && parsed.enabled_count() > firmware)
    {
        return up("madt-exceeds-fw-cfg");
    }
    static_cast<void>(boot::mark_boot_cpu(parsed, current_hardware_id()));
    map = parsed;
    return Status::success();
}

std::string_view start_method_name(const boot::CpuTopologyMap& map) noexcept
{
    return map.method == boot::CpuStartMethod::x86_sipi ? std::string_view{"sipi"} : std::string_view{"unsupported"};
}

Status prepare_boot_cpu(const boot::CpuTopologyMap&)
{
    execution::x86::ok_x86_cpu_locals[0].apic_id = current_hardware_id();
    boot_tsc_features = tsc_features();
    return x86::local_hz ? Status::success() : Status::io_error("local-timer-uncalibrated");
}

u64 current_hardware_id() noexcept
{
    u32 a = 1, b, c, d;
    asm volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d));
    return b >> 24; // Initial APIC id.
}

Status start(ok::smp::CpuId cpu, u64 hardware_id, uptr, uptr stack_top)
{
    uptr cr0, cr3, cr4;
    asm volatile("mov %%cr0, %0; mov %%cr3, %1; mov %%cr4, %2" : "=r"(cr0), "=r"(cr3), "=r"(cr4));
    if (hardware_id > 0xfe || cpu == 0 || cpu >= ok::smp::max_cpus)
    {
        return Status::invalid_argument("x86 secondary start needs an xAPIC id and a secondary slot");
    }
    start_failures[cpu] = {};
#if defined(__x86_64__)
    if ((cr3 >> 32) != 0)
    {
        return Status::unsupported("the boot PML4 lies above the trampoline's 4 GiB reach");
    }
#endif
    if (stack_top - 1 - ram_base >= x86::ram_size || (stack_top & 15) != 0)
    {
        return Status::invalid_argument("x86 secondary stack lies outside the direct map");
    }
    // A halted CPU can still take an NMI on its old TSS until INIT.
    send_icr(hardware_id, delivery_init_assert);
    send_icr(hardware_id, delivery_init_deassert);
    delay_ns(10'000'000);
    execution::x86::prepare_cpu(cpu, static_cast<u32>(hardware_id));

    const usize size = static_cast<usize>(ok_x86_smp_trampoline_end - ok_x86_smp_trampoline);
    auto* page = direct_pointer<volatile u8>(trampoline_base);
    for (usize i = 0; i < size; ++i)
    {
        page[i] = ok_x86_smp_trampoline[i];
    }
    auto& parameters = *direct_pointer<volatile TrampolineParameters>(
        trampoline_base + static_cast<uptr>(ok_x86_smp_trampoline_parameters - ok_x86_smp_trampoline)
    );
    parameters.arrived = 0;
    parameters.cr0 = cr0;
#if defined(__x86_64__)
    // The only root with a low mapping, and only a CPU inside the trampoline
    // loads it. The mapping stays: a CPU that arrives after bring-up gave up on
    // it needs the trampoline to reach the halt loop.
    alignas(4096) static u64 startup[512]{}, pdpt[512]{}, directory[512]{};
    directory[0] = 0x83;
    pdpt[0] = physical_address(directory) | 3;
    startup[511] = direct_pointer<const u64>(cr3)[511];
    startup[0] = physical_address(pdpt) | 3;
    parameters.cr3 = physical_address(startup);
    parameters.kernel_root = cr3;
    // CR4.PCIDE faults outside long mode; load_cpu sets it on the new CPU.
    parameters.cr4 = cr4 & ~(uptr{1} << 17);
#else
    // Keep the SIPI page out of both user and permanent kernel roots.
    alignas(4096) static u64 directory[512]{};
    alignas(32) static u64 startup[4]{};
    directory[0] = 0x83;
    startup[0] = physical_address(directory) | 1;
    startup[x86::kernel_slot] = direct_pointer<const u64>(cr3)[x86::kernel_slot];
    parameters.cr3 = physical_address(startup);
    parameters.kernel_root = cr3;
    parameters.cr4 = cr4;
#endif
    parameters.entry = reinterpret_cast<uptr>(&ok_x86_smp_secondary_entry);
    // The id before the stack and cpu (the trampoline reads them in the
    // opposite order); the copy above cleared it first as well.
    parameters.apic_id = hardware_id + 1;
    parameters.stack = stack_top;
    parameters.cpu = cpu;
    auto& channel = tsc_channels[cpu];
    channel.command.store(0, std::memory_order_relaxed);
    channel.ready.store(0, std::memory_order_relaxed);
    channel.answer.store(0, std::memory_order_relaxed);
    released_cpus[cpu].store(true, std::memory_order_release);
    asm volatile("mfence" : : : "memory");

    constexpr u32 vector = trampoline_base >> 12;
    send_icr(hardware_id, delivery_startup | vector);
    delay_ns(200'000);
    if (parameters.arrived == 0)
    {
        send_icr(hardware_id, delivery_startup | vector);
        delay_ns(200'000);
    }
    // Fail closed: a CPU whose clock is not verified stays parked, and
    // bring-up marks it offline.
    if (synchronize_tsc(cpu) == tsc::Verdict::unsynced)
    {
        return Status::io_error("x86 secondary TSC was not synchronized");
    }
    return Status::success();
}

std::string_view start_failure(ok::smp::CpuId cpu) noexcept
{
    return cpu < ok::smp::max_cpus ? start_failures[cpu] : std::string_view{};
}

std::string_view clock_sync_name() noexcept
{
    const u32 mask = tsc_measured & ok::smp::online_mask();
    if (mask == 0)
    {
        return {};
    }
    auto worst = tsc::Verdict::sync;
    for (ok::smp::CpuId cpu = 0; cpu < ok::smp::max_cpus; ++cpu)
    {
        if ((mask & (u32{1} << cpu)) != 0)
        {
            worst = tsc::worse(worst, tsc_verdicts[cpu]);
        }
    }
    return tsc::name(worst);
}

void send_ipi(ok::smp::CpuId, u64 hardware_id) noexcept
{
    // An interrupt on this CPU must not split the ICR's two writes.
    const auto saved = ArchOperations::save_and_disable_interrupts();
    send_icr(hardware_id, delivery_fixed | lapic::ipi_vector);
    ArchOperations::restore_interrupts(saved);
}

void wait_local() noexcept
{
    auto& timer = x86::pc_timer();
    if (timer.arm({}, true))
    {
        asm volatile("sti; hlt; cli" : : : "memory");
        timer.cancel();
    }
}

void setup_local(ok::smp::CpuId) noexcept
{
    x86::PcTimer::setup(false);
}

void stop_local() noexcept
{
    // INIT and STARTUP still reach a CPU whose local timer is masked and that
    // halts with interrupts disabled; nothing else does.
    lapic::reg(lapic::lvt_timer) = lapic::lvt_masked | lapic::timer_vector;
    lapic::reg(lapic::timer_initial) = 0;
}

void park_self(ok::smp::CpuId cpu) noexcept
{
    park(cpu);
}

bool parked(ok::smp::CpuId cpu, u64) noexcept
{
    return cpu < ok::smp::max_cpus && !released_cpus[cpu].load(std::memory_order_acquire);
}

// INIT puts the CPU back into wait-for-SIPI wherever it is; waiting for a
// STARTUP, it is as parked as park() leaves it.
void abandon(ok::smp::CpuId cpu, u64 hardware_id) noexcept
{
    // Validation can fail before any STARTUP was sent.
    if (cpu >= ok::smp::max_cpus || parked(cpu, hardware_id))
    {
        return;
    }
    send_icr(hardware_id, delivery_init_assert);
    send_icr(hardware_id, delivery_init_deassert);
    released_cpus[cpu].store(false, std::memory_order_release);
}

} // namespace ok::arch::smp

// The trampoline's target, on the CPU's own stack and the boot translation.
extern "C" [[noreturn]] void ok_x86_smp_secondary_entry(ok::smp::CpuId cpu)
{
    const ok::u32 mxcsr = 0x1f80;
    asm volatile("fninit; ldmxcsr %0" : : "m"(mxcsr) : "memory");
    ok::arch::execution::x86::load_cpu(cpu);
    ok::arch::smp::follow_tsc_sync(cpu);
    ok_smp_secondary_main(cpu);
}
