#include "ok/arch/terminal_power.hpp"

#include "ok/arch/native.hpp"
#include "ok/arch/pc8042_reset.hpp"
#include "ok/arch/piix4_pm_poweroff.hpp"

#include <bit>

#if defined(OK_NATIVE_PC8042_REBOOT)
#if OK_NATIVE_PC8042_REBOOT != 1 || !defined(OK_ARCH_TARGET_X86_64) || !defined(__x86_64__)
#error "PC/8042 reboot requires the explicit x86_64 policy value 1"
#endif
#endif

#if defined(OK_NATIVE_QEMU_PIIX4_POWEROFF)
#if OK_NATIVE_QEMU_PIIX4_POWEROFF != 1 || !defined(OK_ARCH_TARGET_X86_64) || !defined(__x86_64__)
#error "QEMU PIIX4 PM poweroff requires the explicit x86_64 policy value 1"
#endif
// These exact native instruction labels allow read-only execution observation.
extern "C" void ok_arch_piix4_pm_control_write(ok::u16, ok::u16) noexcept;
asm(".pushsection .text.ok_arch_piix4_pm_control_write,\"ax\",@progbits\n"
    ".globl ok_arch_piix4_pm_control_write\n"
    ".type ok_arch_piix4_pm_control_write,@function\n"
    "ok_arch_piix4_pm_control_write:\n"
    "movw %di, %dx\n"
    "movw %si, %ax\n"
    ".globl ok_arch_piix4_pm_control_outw\n"
    "ok_arch_piix4_pm_control_outw:\n"
    "outw %ax, %dx\n"
    "ret\n"
    ".size ok_arch_piix4_pm_control_write,.-ok_arch_piix4_pm_control_write\n"
    ".popsection\n");
#endif

#if defined(__x86_64__)
// Keep one exact allocated loop for ordinary HALT and reset-failure observation.
extern "C" [[noreturn]] void ok_arch_terminal_hold() noexcept;
asm(".pushsection .text.ok_arch_terminal_hold,\"ax\",@progbits\n"
    ".globl ok_arch_terminal_hold\n"
    ".type ok_arch_terminal_hold,@function\n"
    "ok_arch_terminal_hold:\n"
    "cli\n"
    "hlt\n"
    "jmp ok_arch_terminal_hold\n"
    ".size ok_arch_terminal_hold,.-ok_arch_terminal_hold\n"
    ".popsection\n");
#endif

namespace ok::arch
{
namespace
{

// Installed once at boot by discover_terminal_power (platform_power.cpp);
// zero means nothing was discovered and both actions stay unsupported.
constinit PlatformPowerControls installed{};

constexpr u32 psci_system_off = 0x84000008;
constexpr u32 psci_system_reset = 0x84000009;

template <Architecture>
struct TerminalBackend
{
    static constexpr bool halt_supported = false;
    static constexpr bool reboot_supported = false;
    static constexpr bool poweroff_supported = false;

    static Status preflight_poweroff() noexcept
    {
        return Status::unsupported("no poweroff backend");
    }

    static Status request_poweroff() noexcept
    {
        return Status::unsupported("no poweroff backend");
    }

    static Status preflight_reboot() noexcept
    {
        return Status::unsupported("no reboot backend");
    }

    static Status request_reboot() noexcept
    {
        return Status::unsupported("no reboot backend");
    }

    static void disable_interrupts() noexcept
    {
    }

    static void hold_once() noexcept
    {
        asm volatile("" ::: "memory");
    }

    [[noreturn]] static void hold_forever() noexcept
    {
        detail::terminal_hold<TerminalBackend>();
    }
};

// Register access of the real target. x86 has ports; every other profile
// reaches its controls by memory-mapped I/O at the installed address.
struct Registers
{
    static u32 swap(u32 value, u8 width) noexcept
    {
        return width == 2 ? __builtin_bswap16(static_cast<u16>(value)) : width == 4 ? __builtin_bswap32(value) : value;
    }

    static u32 read(const PowerRegisterWrite& w) noexcept
    {
#if defined(__x86_64__) || defined(__i386__)
        if (w.io)
        {
            const u16 port = static_cast<u16>(w.address);
            if (w.width == 1)
            {
                u8 value;
                asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
                return value;
            }
            if (w.width == 2)
            {
                u16 value;
                asm volatile("inw %1, %0" : "=a"(value) : "Nd"(port) : "memory");
                return value;
            }
            u32 value;
            asm volatile("inl %1, %0" : "=a"(value) : "Nd"(port) : "memory");
            return value;
        }
#endif
        const auto address = static_cast<uptr>(w.address);
        u32 value = w.width == 1   ? *reinterpret_cast<volatile u8*>(address)
                    : w.width == 2 ? *reinterpret_cast<volatile u16*>(address)
                                   : *reinterpret_cast<volatile u32*>(address);
        if constexpr (std::endian::native == std::endian::big)
        {
            if (w.little_endian)
            {
                value = swap(value, w.width);
            }
        }
        return value;
    }

    static void write(const PowerRegisterWrite& w, u32 value) noexcept
    {
#if defined(__x86_64__) || defined(__i386__)
        if (w.io)
        {
            const u16 port = static_cast<u16>(w.address);
            if (w.width == 1)
            {
                asm volatile("outb %0, %1" : : "a"(static_cast<u8>(value)), "Nd"(port) : "memory");
            }
            else if (w.width == 2)
            {
                asm volatile("outw %0, %1" : : "a"(static_cast<u16>(value)), "Nd"(port) : "memory");
            }
            else
            {
                asm volatile("outl %0, %1" : : "a"(value), "Nd"(port) : "memory");
            }
            return;
        }
#endif
        if constexpr (std::endian::native == std::endian::big)
        {
            if (w.little_endian)
            {
                value = swap(value, w.width);
            }
        }
        const auto address = static_cast<uptr>(w.address);
        if (w.width == 1)
        {
            *reinterpret_cast<volatile u8*>(address) = static_cast<u8>(value);
        }
        else if (w.width == 2)
        {
            *reinterpret_cast<volatile u16*>(address) = static_cast<u16>(value);
        }
        else
        {
            *reinterpret_cast<volatile u32*>(address) = value;
        }
        asm volatile("" ::: "memory");
    }

    static void apply(const PowerRegisterWrite& w) noexcept
    {
        u32 value = w.value;
        if (w.mask != ~u32{0})
        {
            value = (read(w) & ~w.mask) | (w.value & w.mask);
        }
        write(w, value);
    }

    template <usize N>
    static void apply_all(const std::array<PowerRegisterWrite, N>& writes, usize count) noexcept
    {
        for (usize index = 0; index < count && index < N; ++index)
        {
            apply(writes[index]);
        }
    }
};

#if defined(__mips__)
// Malta: the PIIX4 power-management function behind the GT-64120 bridge
// (KSEG1 0xbbe00cf8/cfc; the bridge swaps configuration data for a big-endian
// CPU, so only the address word is byte-swapped, as the OS PCI helper does).
struct MaltaPm
{
    static uptr kseg1(u32 physical) noexcept
    {
        return static_cast<uptr>(static_cast<i64>(static_cast<i32>(0xa0000000u | physical)));
    }

    static u32 address(u8 slot, u8 offset) noexcept
    {
        const u32 value = 0x80000000u | (u32{slot} << 11) | (3u << 8) | (offset & 0xfcu);
        return std::endian::native == std::endian::big ? __builtin_bswap32(value) : value;
    }

    static u32 read(u8 slot, u8 offset) noexcept
    {
        *reinterpret_cast<volatile u32*>(kseg1(0x1be00cf8)) = address(slot, offset);
        asm volatile("sync" ::: "memory");
        return *reinterpret_cast<volatile u32*>(kseg1(0x1be00cfc));
    }

    static void write(u8 slot, u8 offset, u32 value) noexcept
    {
        *reinterpret_cast<volatile u32*>(kseg1(0x1be00cf8)) = address(slot, offset);
        asm volatile("sync" ::: "memory");
        *reinterpret_cast<volatile u32*>(kseg1(0x1be00cfc)) = value;
        asm volatile("sync" ::: "memory");
    }

    // PMBA (0x40) gets the installed I/O base and PMREGMISC (0x80) bit 0
    // enables PM I/O decoding; the poweroff writes then reach PMCNTRL.
    static void enable(u8 slot, u16 base) noexcept
    {
        write(slot, 0x40, u32{base} | 1u);
        write(slot, 0x80, read(slot, 0x80) | 1u);
    }
};
#endif

#if defined(__aarch64__) || defined(__arm__)
// SMCCC 32-bit function ids through the conduit the device tree names.
inline i32 psci_call(u32 function, u8 conduit) noexcept
{
#if defined(__aarch64__)
    register u64 x0 asm("x0") = function;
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
    register u32 r0 asm("r0") = function;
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
#endif

// The platform's final actions, shared by every profile compiled for its real
// target: the mechanism discovered at boot, or a refusal before anything
// changes. A request that returns leaves the caller holding the CPU.
struct PlatformActions
{
    static Status preflight(PowerMechanism mechanism) noexcept
    {
        return mechanism == PowerMechanism::none
                   ? Status::unsupported("no platform power control was discovered at boot")
                   : Status::success();
    }

    static Status request_poweroff() noexcept
    {
        switch (installed.poweroff)
        {
            case PowerMechanism::register_write:
#if defined(__mips__)
                if (installed.malta_pm_enable)
                {
                    MaltaPm::enable(installed.malta_pm_slot, installed.malta_pm_base);
                }
#endif
                Registers::apply_all(installed.poweroff_writes, installed.poweroff_count);
                break;
            case PowerMechanism::psci:
#if defined(__aarch64__) || defined(__arm__)
                static_cast<void>(psci_call(psci_system_off, installed.psci_conduit));
#endif
                break;
            case PowerMechanism::gpio_line:
            {
                // Direction first (output), then the active level on the data register.
                const PowerRegisterWrite direction{installed.gpio_block, installed.gpio_mask, installed.gpio_mask, 4};
                const PowerRegisterWrite data{
                    installed.gpio_block + 8,
                    installed.gpio_active_low ? 0u : installed.gpio_mask,
                    installed.gpio_mask,
                    4
                };
                Registers::apply(direction);
                Registers::apply(data);
                break;
            }
            default:
                return Status::unsupported("no platform poweroff control was discovered at boot");
        }
        return Status::io_error("platform poweroff request returned");
    }

    static Status request_reboot() noexcept
    {
        switch (installed.reboot)
        {
            case PowerMechanism::register_write:
            case PowerMechanism::acpi_reset:
                Registers::apply_all(installed.reboot_writes, installed.reboot_count);
                break;
            case PowerMechanism::psci:
#if defined(__aarch64__) || defined(__arm__)
                static_cast<void>(psci_call(psci_system_reset, installed.psci_conduit));
#endif
                break;
            default:
                return Status::unsupported("no platform reboot control was discovered at boot");
        }
        return Status::io_error("platform reboot request returned");
    }
};

#if defined(__x86_64__) || defined(__i386__)
struct Pc8042Ports
{
    static u8 read_status() noexcept
    {
        u8 value;
        asm volatile("inb %1, %0" : "=a"(value) : "Nd"(u16{0x64}) : "memory");
        return value;
    }

    static void write_command(u8 value) noexcept
    {
        asm volatile("outb %0, %1" : : "a"(value), "Nd"(u16{0x64}) : "memory");
    }

    static void pause() noexcept
    {
        asm volatile("pause" ::: "memory");
    }
};

// x86 reboot: the FADT reset register when firmware declares one, else the
// 8042 controller's reset pulse (whose preflight polls its status port).
struct X86Reboot
{
    static bool reset_register() noexcept
    {
        return installed.reboot_count != 0;
    }

    static Status preflight() noexcept
    {
        if (installed.reboot != PowerMechanism::acpi_reset)
        {
            return Status::unsupported("no platform reboot control was discovered at boot");
        }
        return reset_register() ? Status::success() : detail::Pc8042Reset<Pc8042Ports>::preflight();
    }

    static Status request() noexcept
    {
        if (installed.reboot != PowerMechanism::acpi_reset)
        {
            return Status::unsupported("no platform reboot control was discovered at boot");
        }
        if (reset_register())
        {
            static_cast<void>(PlatformActions::request_reboot());
        }
        // A reset register that did not reset falls through to the 8042.
        return detail::Pc8042Reset<Pc8042Ports>::request();
    }
};
#endif

#if defined(__x86_64__)
template <>
struct TerminalBackend<Architecture::x86_64>
{
    static constexpr bool halt_supported = true;
    static constexpr bool reboot_supported = true;
    static constexpr bool poweroff_supported = true;
#if defined(OK_NATIVE_QEMU_PIIX4_POWEROFF)
    struct Configuration
    {
        static u32 read_configuration(u8 slot, u8 function, u8 offset) noexcept
        {
            // Local IRQ closure serializes each CF8/CFC pair on this one-CPU profile.
            // This does not supply a cross-CPU PCI configuration lock.
            u64 flags;
            asm volatile("pushfq; popq %0; cli" : "=r"(flags) : : "memory");
            u32 previous;
            asm volatile("inl %1, %0" : "=a"(previous) : "Nd"(u16{0xcf8}) : "memory");
            const u32 address = 0x80000000u | (u32{slot} << 11) | (u32{function} << 8) | (offset & 0xfcu);
            asm volatile("outl %0, %1" : : "a"(address), "Nd"(u16{0xcf8}) : "memory");
            u32 value;
            asm volatile("inl %1, %0" : "=a"(value) : "Nd"(u16{0xcfc}) : "memory");
            asm volatile("outl %0, %1" : : "a"(previous), "Nd"(u16{0xcf8}) : "memory");
            asm volatile("pushq %0; popfq" : : "r"(flags) : "memory", "cc");
            return value;
        }
    };

    struct Control
    {
        static u16 read_control(u16 port) noexcept
        {
            u16 value;
            asm volatile("inw %1, %0" : "=a"(value) : "Nd"(port) : "memory");
            return value;
        }

        static void write_control(u16 port, u16 value) noexcept
        {
            ok_arch_piix4_pm_control_write(port, value);
        }
    };

    // The explicit QEMU PIIX4 policy keeps its PCI-discovered PM block.
    static Status preflight_poweroff() noexcept
    {
        return detail::Piix4PmPoweroff<Configuration, Control>::preflight();
    }

    static Status request_poweroff() noexcept
    {
        return detail::Piix4PmPoweroff<Configuration, Control>::request();
    }
#else
    static Status preflight_poweroff() noexcept
    {
        return PlatformActions::preflight(installed.poweroff);
    }

    static Status request_poweroff() noexcept
    {
        return PlatformActions::request_poweroff();
    }
#endif
#if defined(OK_NATIVE_PC8042_REBOOT)
    // The explicit PC/8042 policy resets through the controller only.
    static Status preflight_reboot() noexcept
    {
        return detail::Pc8042Reset<Pc8042Ports>::preflight();
    }

    static Status request_reboot() noexcept
    {
        return detail::Pc8042Reset<Pc8042Ports>::request();
    }
#else
    static Status preflight_reboot() noexcept
    {
        return X86Reboot::preflight();
    }

    static Status request_reboot() noexcept
    {
        return X86Reboot::request();
    }
#endif
    static void disable_interrupts() noexcept
    {
        asm volatile("cli" ::: "memory");
    }

    [[noreturn]] static void hold_forever() noexcept
    {
        ok_arch_terminal_hold();
    }

    static void hold_once() noexcept
    {
        asm volatile("hlt" ::: "memory");
    }
};
#endif

// The other nine profiles, compiled for their real target only (a hosted
// build of another profile keeps the unsupported default): HALT masks
// interrupts and runs the CPU's wait instruction (a spin where the profile
// has none) for ever; POWEROFF and REBOOT use the control discovered at boot,
// and refuse before anything changes when there is none.
template <Architecture A>
struct PlatformBackend
{
    static constexpr bool halt_supported = true;
    static constexpr bool reboot_supported = true;
    static constexpr bool poweroff_supported = true;

    static Status preflight_poweroff() noexcept
    {
        return PlatformActions::preflight(installed.poweroff);
    }

    static Status request_poweroff() noexcept
    {
        return PlatformActions::request_poweroff();
    }

    static Status preflight_reboot() noexcept
    {
#if defined(__i386__)
        return X86Reboot::preflight();
#else
        return PlatformActions::preflight(installed.reboot);
#endif
    }

    static Status request_reboot() noexcept
    {
#if defined(__i386__)
        return X86Reboot::request();
#else
        return PlatformActions::request_reboot();
#endif
    }

    static void disable_interrupts() noexcept
    {
        detail::NativeInstructions<A>::disable_interrupts();
    }

    static void hold_once() noexcept
    {
        detail::NativeInstructions<A>::halt();
    }

    [[noreturn]] static void hold_forever() noexcept
    {
        detail::terminal_hold<PlatformBackend>();
    }
};

#if !defined(__x86_64__)                                                                                               \
    && (defined(__i386__) || defined(__aarch64__) || defined(__arm__) || defined(__riscv) || defined(__loongarch__)    \
        || defined(__mips__) || defined(__powerpc__) || defined(__PPC__))
template <>
struct TerminalBackend<configured_architecture()> : PlatformBackend<configured_architecture()>
{
};
#endif

using SelectedBackend = TerminalBackend<configured_architecture()>;
static_assert(detail::TerminalPowerBackend<SelectedBackend>);

} // namespace

void install_platform_power(const PlatformPowerControls& controls) noexcept
{
    installed = controls;
}

const PlatformPowerControls& platform_power() noexcept
{
    return installed;
}

bool terminal_power_action_supported(SystemPowerAction action) noexcept
{
    return detail::terminal_supported<SelectedBackend>(action);
}

Status preflight_terminal_power_action(SystemPowerAction action) noexcept
{
    return detail::terminal_preflight<SelectedBackend>(action);
}

Status close_shutdown_interrupt_admission() noexcept
{
    if constexpr (!SelectedBackend::halt_supported)
    {
        return Status::unsupported("shutdown interrupt closure is not supported by this architecture");
    }
    SelectedBackend::disable_interrupts();
    return Status::success();
}

[[noreturn]] void terminal_power_action(SystemPowerAction action) noexcept
{
    detail::terminal_dispatch<SelectedBackend>(action);
}

} // namespace ok::arch
