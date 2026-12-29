// Boot-time discovery of the platform's poweroff and reset controls for the
// terminal backends of src/arch/terminal_power.cpp (docs/modules/platform-power.md).
// It runs once from kernel_main, before translation changes, other CPUs or
// user code, reads the firmware description the boot handoff kept and installs
// what it found. Nothing here writes a power register.
//
// Clock discovery reuses these ACPI and FDT handoffs.
#include "../boot/pci.hpp"
#include "ok/arch/pci_config.hpp"
#include "ok/arch/pci_window.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/arch/terminal_power.hpp"
#include "ok/boot/acpi.hpp"
#include "ok/boot/boot_memory.hpp"
#include "ok/boot/fdt.hpp"
#include "ok/boot/qualified_memory.hpp"
#include "platform_rtc.hpp"

#include <span>
#include <string_view>

namespace ok::arch
{
namespace
{

struct Report
{
    std::string_view poweroff{"none"};
    std::string_view reboot{"none"};
    std::string_view reason{};
};

[[maybe_unused]] std::span<const std::byte> fdt_blob(std::string_view& reason)
{
    const auto& memory = boot::kernel_boot_memory();
    if (memory.qualified == nullptr || memory.qualified->source().source.format != boot::FirmwareFormat::fdt)
    {
        reason = "no-device-tree";
        return {};
    }
    const auto blob = memory.qualified->source().source_storage;
    if (!blob.size || blob.size > boot::max_fdt_bytes)
    {
        reason = "device-tree-size";
        return {};
    }
    return {
        reinterpret_cast<const std::byte*>(static_cast<uptr>(blob.address) + memory.direct_offset),
        static_cast<usize>(blob.size)
    };
}

[[maybe_unused]] PowerRegisterWrite memory_write(const boot::FdtRegisterWrite& write)
{
    return {write.address, write.value, write.mask, write.width, false, false};
}

#if defined(__x86_64__) || defined(__i386__)
// The boot identity map (x86_64) or the paging-disabled bootstrap (i386)
// covers the first GiB, where QEMU's pc firmware keeps its ACPI tables.
constexpr u64 identity_limit = 0x40000000;

std::span<const std::byte> identity_window(void*, u64 physical, usize size)
{
    if (physical == 0 || physical >= identity_limit || size > identity_limit - physical)
    {
        return {};
    }
    return {reinterpret_cast<const std::byte*>(static_cast<uptr>(physical)), size};
}

PowerRegisterWrite acpi_write(const boot::AcpiRegister& reg, u32 value, u32 mask)
{
    return {reg.address, value, mask, reg.width, reg.space == boot::AcpiSpace::io, false};
}

void discover(PlatformPowerControls& controls, Report& report)
{
    // The 8042 reset pulse is the PC's reboot of last resort, with or without ACPI.
    controls.reboot = PowerMechanism::acpi_reset;
    report.reboot = "8042";
    const boot::PhysicalReader reader{&identity_window, nullptr};
    u64 rsdp = 0;
    boot::AcpiPowerControl acpi{};
    if (!boot::find_acpi_rsdp(reader, rsdp))
    {
        report.reason = "acpi-absent";
        return;
    }
    if (auto status = boot::parse_acpi_power(reader, rsdp, acpi); !status)
    {
        report.reason = status.message();
        return;
    }
    const auto usable = [](const boot::AcpiRegister& reg)
    { return reg.present && (reg.space == boot::AcpiSpace::io || reg.address < identity_limit); };
    if (acpi.reset.present && usable(acpi.reset))
    {
        controls.reboot_writes[0] = acpi_write(acpi.reset, acpi.reset_value, ~u32{0});
        controls.reboot_count = 1;
        report.reboot = "acpi-reset-register";
    }
    if (!acpi.s5)
    {
        report.reason = "acpi-no-s5";
        return;
    }
    // SLP_TYP (bits 12:10) and SLP_EN (bit 13) of PM1x_CNT; the
    // hardware-reduced sleep control register has them at 4:2 and 5.
    if (acpi.pm1a_control.present && usable(acpi.pm1a_control) && acpi.pm1a_control.width == 2)
    {
        controls.poweroff_writes[0] = acpi_write(acpi.pm1a_control, (u32{acpi.s5_a} & 7) << 10 | 1u << 13, 0x3c00);
        controls.poweroff_count = 1;
        if (acpi.pm1b_control.present && usable(acpi.pm1b_control) && acpi.pm1b_control.width == 2)
        {
            controls.poweroff_writes[controls.poweroff_count++] =
                acpi_write(acpi.pm1b_control, (u32{acpi.s5_b} & 7) << 10 | 1u << 13, 0x3c00);
        }
        controls.poweroff = PowerMechanism::register_write;
        report.poweroff = "acpi-pm1-s5";
    }
    else if (acpi.hardware_reduced && acpi.sleep_control.present && usable(acpi.sleep_control))
    {
        controls.poweroff_writes[0] = acpi_write(acpi.sleep_control, (u32{acpi.s5_a} & 7) << 2 | 1u << 5, 0x3c);
        controls.poweroff_count = 1;
        controls.poweroff = PowerMechanism::register_write;
        report.poweroff = "acpi-sleep-control-s5";
    }
}

#elif defined(__aarch64__) || defined(__arm__)
i32 psci_version(u8 conduit)
{
#if defined(__aarch64__)
    register u64 x0 asm("x0") = 0x84000000; // PSCI_VERSION
    if (conduit == 2)
    {
        asm volatile("smc #0"
                     : "+r"(x0)
                     :
                     : "x1",
                       "x2",
                       "x3",
                       "x4",
                       "x5",
                       "x6",
                       "x7",
                       "x8",
                       "x9",
                       "x10",
                       "x11",
                       "x12",
                       "x13",
                       "x14",
                       "x15",
                       "x16",
                       "x17",
                       "memory");
    }
    else
    {
        asm volatile("hvc #0"
                     : "+r"(x0)
                     :
                     : "x1",
                       "x2",
                       "x3",
                       "x4",
                       "x5",
                       "x6",
                       "x7",
                       "x8",
                       "x9",
                       "x10",
                       "x11",
                       "x12",
                       "x13",
                       "x14",
                       "x15",
                       "x16",
                       "x17",
                       "memory");
    }
    return static_cast<i32>(x0);
#else
    register u32 r0 asm("r0") = 0x84000000;
    if (conduit == 2)
    {
        asm volatile(".inst 0xe1600070" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "memory"); // smc #0
    }
    else
    {
        asm volatile(".inst 0xe1400070" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "memory"); // hvc #0
    }
    return static_cast<i32>(r0);
#endif
}

void discover(PlatformPowerControls& controls, Report& report)
{
    const auto blob = fdt_blob(report.reason);
    boot::FdtPowerMap map{};
    if (blob.empty())
    {
        return;
    }
    if (auto status = boot::parse_fdt_power(blob, map); !status)
    {
        report.reason = status.message();
        return;
    }
    if (map.psci == boot::FdtPsciConduit::none)
    {
        report.reason = "psci-0.2-absent";
        return;
    }
    const u8 conduit = map.psci == boot::FdtPsciConduit::smc ? 2 : 1;
    // SYSTEM_OFF and SYSTEM_RESET exist from PSCI 0.2 (major.minor in 31:16, 15:0).
    if (psci_version(conduit) < 0x2)
    {
        report.reason = "psci-version-below-0.2";
        return;
    }
    controls.psci_conduit = conduit;
    controls.poweroff = controls.reboot = PowerMechanism::psci;
    report.poweroff = conduit == 2 ? "psci-smc-system-off" : "psci-hvc-system-off";
    report.reboot = conduit == 2 ? "psci-smc-system-reset" : "psci-hvc-system-reset";
}

#elif defined(__riscv) || defined(__loongarch__)
void discover(PlatformPowerControls& controls, Report& report)
{
    const auto blob = fdt_blob(report.reason);
    boot::FdtPowerMap map{};
    if (blob.empty())
    {
        return;
    }
    if (auto status = boot::parse_fdt_power(blob, map); !status)
    {
        report.reason = status.message();
        return;
    }
    // Physical addresses are the CPU's: M-mode RISC-V has no translation and
    // the LoongArch kernel reaches MMIO through its identity window.
    if (map.syscon_poweroff.present)
    {
        controls.poweroff_writes[0] = memory_write(map.syscon_poweroff);
        controls.poweroff_count = 1;
        controls.poweroff = PowerMechanism::register_write;
        report.poweroff = "syscon-poweroff";
    }
    if (map.syscon_reboot.present)
    {
        controls.reboot_writes[0] = memory_write(map.syscon_reboot);
        controls.reboot_count = 1;
        controls.reboot = PowerMechanism::register_write;
        report.reboot = "syscon-reboot";
    }
    if (!map.syscon_poweroff.present || !map.syscon_reboot.present)
    {
        report.reason = "syscon-node-absent";
    }
}

#elif defined(__powerpc__) || defined(__PPC__)
void discover(PlatformPowerControls& controls, Report& report)
{
    const auto blob = fdt_blob(report.reason);
    boot::FdtPowerMap map{};
    if (blob.empty())
    {
        return;
    }
    if (auto status = boot::parse_fdt_power(blob, map); !status)
    {
        report.reason = status.message();
        return;
    }
    // GPIO block: GPDIR at +0, GPDAT at +8; pin 0 is the most significant bit.
    if (map.gpio_poweroff && in_ccsr(map.gpio_controller, 12))
    {
        controls.gpio_block = ccsr_virtual + (map.gpio_controller - ccsr_physical);
        controls.gpio_mask = 1u << (31 - map.gpio_pin);
        controls.gpio_active_low = map.gpio_active_low;
        controls.poweroff = PowerMechanism::gpio_line;
        report.poweroff = "e500-gpio-poweroff";
    }
    // GUTS RSTCR (offset 0xb0): HRESET_REQ (bit 1) resets the platform.
    if (map.guts_rstcr && in_ccsr(map.guts, 0xb4))
    {
        controls.reboot_writes[0] = {ccsr_virtual + (map.guts - ccsr_physical) + 0xb0, 0x2, ~u32{0}, 4, false, false};
        controls.reboot_count = 1;
        controls.reboot = PowerMechanism::register_write;
        report.reboot = "e500-guts-rstcr";
    }
    if (controls.poweroff == PowerMechanism::none || controls.reboot == PowerMechanism::none)
    {
        report.reason = "e500-control-absent-or-outside-ccsr";
    }
}

#elif defined(__mips__)
// Malta has no firmware description of its power controls: the board fixes
// the FPGA's SOFTRES register and the PIIX4 south bridge, whose power
// management function is found on bus 0 behind the GT-64120.
uptr kseg1(u32 physical)
{
    return static_cast<uptr>(static_cast<i64>(static_cast<i32>(0xa0000000u | physical)));
}

constexpr u16 malta_pm_base = 0x1000;       // an unused port of the ISA/PCI I/O window
constexpr u32 malta_io_window = 0x18000000; // PCI I/O space as the CPU sees it
constexpr u32 malta_softres = 0x1f000500;   // FPGA: writing 0x42 resets the board

void discover(PlatformPowerControls& controls, Report& report)
{
    controls.reboot_writes[0] = {kseg1(malta_softres), 0x42, ~u32{0}, 4, false, false};
    controls.reboot_count = 1;
    controls.reboot = PowerMechanism::register_write;
    report.reboot = "malta-fpga-softres";
    for (u8 slot = 0; slot < 32; ++slot)
    {
        const u32 identity = pci_config_read({slot, 3}, 0);
        if (identity != 0x71138086u) // Intel 82371AB/EB PIIX4 power management
        {
            continue;
        }
        controls.malta_pm_enable = true;
        controls.malta_pm_slot = slot;
        controls.malta_pm_base = malta_pm_base;
        // PMCNTRL (PMBA + 4): SUS_TYP 0 (soft off) with SUS_EN (bit 13).
        controls.poweroff_writes[0] = {kseg1(malta_io_window + malta_pm_base + 4), 1u << 13, 0x3c00, 2, false, true};
        controls.poweroff_count = 1;
        controls.poweroff = PowerMechanism::register_write;
        report.poweroff = "malta-piix4-pm-s5";
        return;
    }
    report.reason = "piix4-pm-absent";
}

#else
void discover(PlatformPowerControls&, Report& report)
{
    report.reason = "no-platform-backend";
}
#endif

} // namespace

void discover_terminal_power(PowerReportWrite write) noexcept
{
    PlatformPowerControls controls{};
    Report report{};
    discover(controls, report);
    install_platform_power(controls);
    if (write == nullptr)
    {
        return;
    }
    write("OK_POWER_PLATFORM poweroff=");
    write(report.poweroff);
    write(" reboot=");
    write(report.reboot);
    if (!report.reason.empty())
    {
        write(" reason=");
        write(report.reason);
    }
    write("\n");
}

void discover_pci_hosts()
{
    auto& table = boot::pci_hosts;
#if defined(__arm__) || defined(__aarch64__) || defined(__riscv)
    std::string_view reason;
    if (boot::parse_fdt_pci(fdt_blob(reason), table.hosts[0]))
    {
        table.count = 1;
    }
#else
#if defined(__x86_64__) || defined(__i386__)
    const boot::PhysicalReader reader{&identity_window, nullptr};
    u64 rsdp = 0;
    if (boot::find_acpi_rsdp(reader, rsdp))
    {
        static_cast<void>(boot::parse_acpi_mcfg(reader, rsdp, table));
    }
#endif
    if (!table.count)
    {
        table.count = 1;
#if defined(__loongarch__)
        table.hosts[0].ecam = 0x20000000;
        table.hosts[0].last_bus = 127;
#endif
    }
    for (usize i = 0; i < table.count; ++i)
    {
        auto& host = table.hosts[i];
        for (const auto w :
             {pci_driver_window<configured_architecture()>(), pci_driver_spare_window<configured_architecture()>()})
        {
            if (w.size)
            {
                host.ranges[host.count++] = {w.base, w.base, w.size};
            }
        }
#if defined(__x86_64__) || defined(__i386__)
        host.ranges[host.count++] = {0xc000, 0xc000, 0x3000, false, true};
#if defined(__x86_64__)
        // Firmware BARs can lie above the two legacy direct windows.
        host.ranges[host.count++] = {0xe0000000, 0xe0000000, 0x1ec00000};
#endif
#endif
    }
#endif
}

void discover_realtime_source([[maybe_unused]] void (*write)(std::string_view text)) noexcept
{
#if defined(OK_ARCH_TARGET_LOONGARCH64) || defined(OK_ARCH_TARGET_PPC)
#if defined(OK_ARCH_TARGET_LOONGARCH64)
    constexpr auto device = boot::FdtRtc::ls7a;
#else
    constexpr auto device = boot::FdtRtc::ds1338;
#endif
    std::string_view reason;
    const auto blob = fdt_blob(reason);
    const auto base = blob.empty() ? Result<uptr>{Status::unsupported(reason)} : rtc_registers(blob, device);
    install_fdt_clock(base ? base.value() : 0);

    if (!write)
    {
        return;
    }
    // A reading for the log only: the runtime publishes the time, once
    // (initialize_realtime).
    const auto now = read_epoch_source();
    write("OK_RTC_PLATFORM device=");
    write(!base ? "none" : device == boot::FdtRtc::ls7a ? "ls7a" : "ds1338");
    write(" description=fdt");
    if (!now)
    {
        write(" available=0 reason=");
        write(base ? now.status().message() : base.status().message());
    }
    else
    {
        write(" available=1 epoch_seconds=");
        auto seconds = static_cast<u64>(now.value().time.seconds);
        char digits[20];
        usize start = sizeof(digits);
        do
        {
            digits[--start] = static_cast<char>('0' + seconds % 10);
            seconds /= 10;
        } while (seconds);
        write({digits + start, sizeof(digits) - start});
    }
    write("\n");
#elif defined(__x86_64__) || defined(__i386__) || defined(__mips__)
    CmosClock clock{.present = true};
    // Malta has no firmware description of its clock. A PC without readable
    // ACPI tables still has one at the ISA ports.
    std::string_view century{"window-1970-2069"};
#if defined(__x86_64__) || defined(__i386__)
    const boot::PhysicalReader reader{&identity_window, nullptr};
    u64 rsdp = 0;
    boot::AcpiCmosClock acpi{};
    if (boot::find_acpi_rsdp(reader, rsdp) && boot::parse_acpi_cmos_clock(reader, rsdp, acpi))
    {
        clock = {.present = !acpi.absent, .century_index = acpi.century_index};
        if (acpi.century_index)
        {
            century = "acpi-fadt";
        }
    }
#endif
    install_cmos_clock(clock);
    if (write == nullptr)
    {
        return;
    }
    write("OK_RTC_PLATFORM device=");
    write(clock.present ? "mc146818" : "none");
    if (clock.present)
    {
        write(" century=");
        write(century);
    }
    write("\n");
#endif
}

} // namespace ok::arch
