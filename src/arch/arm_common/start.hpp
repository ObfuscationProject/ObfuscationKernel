#pragma once

#include "gicv2.hpp"
#include "ok/arch/smp.hpp"
#include "ok/boot/boot_memory.hpp"
#include "ok/boot/fdt.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/smp/bringup.hpp"

#include <array>
#include <concepts>

// QEMU virt secondaries start through PSCI CPU_ON on the conduit the device
// tree's /psci node names; IPIs are GICv2 SGIs and each CPU's local timer is
// its banked physical timer (PPI 30).
namespace ok::arch::smp
{
namespace
{
using arm::GicV2;

constexpr u32 psci_version = 0x84000000;
constexpr u32 psci_cpu_off = 0x84000002;
constexpr i64 psci_affinity_off = 1;
constexpr uptr ram_begin = 0x40000000;
constexpr u8 no_interface = GicV2::no_interface;

template <typename Platform>
concept PsciPlatform = requires(ok::smp::CpuId cpu, typename Platform::Start& block) {
    { Platform::template call<boot::CpuStartMethod::psci_hvc>(0, 0, 0, 0) } -> std::same_as<i64>;
    { Platform::template call<boot::CpuStartMethod::psci_smc>(0, 0, 0, 0) } -> std::same_as<i64>;
    { Platform::prepare(cpu, block) } -> std::same_as<Status>;
    { Platform::publish(block) } -> std::same_as<void>;
    { Platform::initialize_local() } -> std::same_as<void>;
    { Platform::disable_timer() } -> std::same_as<void>;
    { Platform::hardware_id() } -> std::same_as<u64>;
};
static_assert(PsciPlatform<NativePsci>);

constinit boot::CpuStartMethod conduit{boot::CpuStartMethod::none};
constinit u32 cpu_on{};
constinit std::array<NativePsci::Start, ok::smp::max_cpus> starts{};

i64 psci(boot::CpuStartMethod method, u64 function, u64 first = 0, u64 second = 0, u64 third = 0)
{
    return method == boot::CpuStartMethod::psci_smc
               ? NativePsci::call<boot::CpuStartMethod::psci_smc>(function, first, second, third)
               : NativePsci::call<boot::CpuStartMethod::psci_hvc>(function, first, second, third);
}

// The interface number GICD_SGIR targets, read by the CPU it names.
u8 own_interface()
{
    const auto mask = GicV2::cpu_target_mask();
    return mask == 0 ? no_interface : static_cast<u8>(__builtin_ctz(mask));
}

} // namespace

Status discover(boot::CpuTopologyMap& map)
{
    const auto& memory = boot::kernel_boot_memory();
    if (memory.qualified == nullptr || memory.qualified->source().source.format != boot::FirmwareFormat::fdt)
    {
        return Status::not_found("the boot handoff kept no device tree");
    }
    const auto blob = memory.qualified->source().source_storage;
    if (blob.address < ram_begin || blob.address >= NativePsci::ram_end
        || blob.size > NativePsci::ram_end - blob.address)
    {
        return Status::unsupported("the device tree lies outside the kernel's RAM mapping");
    }
    boot::CpuTopologyMap parsed{};
    if (auto status = boot::parse_fdt_cpus(
            {reinterpret_cast<const std::byte*>(static_cast<uptr>(blob.address)), static_cast<usize>(blob.size)},
            boot::FdtCpuFlavor::arm,
            parsed
        );
        !status)
    {
        return status;
    }
    // A uniprocessor boot never calls the firmware. Otherwise the conduit must
    // answer PSCI 0.2 or later before any CPU is started through it.
    if (parsed.count > 1 && parsed.method != boot::CpuStartMethod::none && psci(parsed.method, psci_version) < 0x2)
    {
        parsed.method = boot::CpuStartMethod::none;
        parsed.up_reason = "psci-version-unsupported";
    }
    if (parsed.count > 1)
    {
        boot::mark_boot_cpu(parsed, current_hardware_id());
    }
    map = parsed;
    return Status::success();
}

std::string_view start_method_name(const boot::CpuTopologyMap& map) noexcept
{
    switch (map.method)
    {
        case boot::CpuStartMethod::psci_hvc:
            return "psci-hvc";
        case boot::CpuStartMethod::psci_smc:
            return "psci-smc";
        default:
            return "unsupported";
    }
}

std::string_view clock_sync_name() noexcept
{
    return {}; // The generic timer's system counter is shared by architecture.
}

Status prepare_boot_cpu(const boot::CpuTopologyMap& map)
{
    if (map.method != boot::CpuStartMethod::psci_hvc && map.method != boot::CpuStartMethod::psci_smc)
    {
        return Status::unsupported("start-method-not-psci");
    }
    for (ok::smp::CpuId cpu = 0; cpu < ok::smp::max_cpus; ++cpu)
    {
        GicV2::set_cpu_interface(cpu, no_interface);
    }
    // execution::initialize() reset this CPU's banked lines; the IPI SGI stays on.
    GicV2::enable_cpu_lines();
    GicV2::set_cpu_interface(0, own_interface());
    if (GicV2::cpu_interface_number(0) == no_interface)
    {
        return Status::unsupported("gic-interface-missing");
    }
    conduit = map.method;
    cpu_on = map.psci_cpu_on & NativePsci::function_mask;
    return Status::success();
}

u64 current_hardware_id() noexcept
{
    return NativePsci::hardware_id();
}

Status start(ok::smp::CpuId cpu, u64 hardware_id, uptr, uptr stack_top)
{
    if (cpu == 0 || cpu >= ok::smp::max_cpus || conduit == boot::CpuStartMethod::none)
    {
        return Status::invalid_argument("no PSCI start path for this CPU");
    }
    auto& start = starts[cpu];
    start = {};
    if (auto status = NativePsci::prepare(cpu, start); !status)
    {
        return status;
    }
    start.stack_top = stack_top;
    start.entry = reinterpret_cast<uptr>(&ok_smp_secondary_main);
    start.cpu = cpu;
    // The new CPU reads its start block with the MMU and caches off.
    NativePsci::publish(start);
    const auto result =
        psci(conduit, cpu_on, hardware_id, reinterpret_cast<uptr>(NativePsci::entry), reinterpret_cast<uptr>(&start));
    if (result < 0)
    {
        return Status::io_error("PSCI CPU_ON refused the CPU");
    }
    return Status::success();
}

void setup_local(ok::smp::CpuId cpu) noexcept
{
    GicV2::reset_cpu_lines();
    GicV2::set_cpu_interface(cpu, own_interface());
    NativePsci::initialize_local();
}

void send_ipi(ok::smp::CpuId cpu, u64) noexcept
{
    const auto interface_number = GicV2::cpu_interface_number(cpu);
    if (interface_number >= 8)
    {
        return;
    }
    // The reasons stored in the target's record are visible before the SGI.
    asm volatile("dsb ishst" : : : "memory");
    GicV2::raise_ipi(u32{1} << interface_number);
}

void wait_local() noexcept
{
    // CPU 0 owns deadlines. Routed lines and SGIs wake WFI even with IRQs masked.
    NativePsci::disable_timer();
    asm volatile("dsb sy; wfi" : : : "memory");
    ok::smp::local_interrupt_wake();
    ok::smp::rcu_resume();
    const u32 acknowledge = GicV2::claim();
    const u32 id = acknowledge & 0x3ff;
    if (id == GicV2::spurious_id)
    {
        return;
    }
    if (id < 16)
    {
        asm volatile("dmb ish" : : : "memory");
        GicV2::complete(acknowledge);
        static_cast<void>(ok::smp::receive_ipi());
    }
    else if (id >= 32 && id < 1020 && ok::interrupt::platform_irqs_started())
    {
        ok_interrupt_top_half(static_cast<ok::interrupt::IrqLine>(id));
    }
    else
    {
        if (id < 1020)
        {
            GicV2::complete(acknowledge);
        }
        if (id == GicV2::timer_ppi)
        {
            ok::smp::local_tick();
        }
    }
}

void stop_local() noexcept
{
    NativePsci::disable_timer();
    GicV2::disable_cpu_lines();
}

void park_self(ok::smp::CpuId) noexcept
{
    // CPU_OFF does not return; the stack is not touched after the call.
    // Should the firmware refuse, the CPU stays on and the requester's
    // AFFINITY_INFO wait times out.
    asm volatile("dsb sy" : : : "memory");
    static_cast<void>(psci(conduit, psci_cpu_off));
    for (;;)
    {
        asm volatile("wfe" : : : "memory");
    }
}

// PSCI cannot stop another CPU: a late target must park itself.
void abandon(ok::smp::CpuId, u64) noexcept
{
}

std::string_view start_failure(ok::smp::CpuId) noexcept
{
    return {};
}

bool parked(ok::smp::CpuId, u64 hardware_id) noexcept
{
    if (conduit == boot::CpuStartMethod::none)
    {
        return false;
    }
    return psci(conduit, NativePsci::affinity_info, hardware_id, 0) == psci_affinity_off;
}

} // namespace ok::arch::smp
