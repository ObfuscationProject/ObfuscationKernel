#pragma once

#include "ok/arch/arch.hpp"
#include "ok/core/power.hpp"

#include <array>
#include <string_view>

namespace ok::arch
{

// Selected backend capability; callers separately prove retirement and clean sealing.
[[nodiscard]] bool terminal_power_action_supported(SystemPowerAction action) noexcept;
[[nodiscard]] Status preflight_terminal_power_action(SystemPowerAction action) noexcept;
[[nodiscard]] Status close_shutdown_interrupt_admission() noexcept;

// Kernel-internal final boundary. Unsupported values also remain here forever.
[[noreturn]] void terminal_power_action(SystemPowerAction action) noexcept;

// Platform power controls found at boot (src/arch/platform_power.cpp) and
// consumed by the selected backend. Before discovery, or when discovery found
// nothing, both actions stay unsupported and HALT holds the CPU.
enum class PowerMechanism : u8
{
    none,
    register_write, // writes[] (ACPI PM1 / sleep control, FDT syscon, Malta PIIX4 PM)
    acpi_reset,     // reset register, else the 8042 (x86)
    psci,           // SYSTEM_OFF / SYSTEM_RESET through conduit
    gpio_line,      // Freescale GPIO pin (e500 gpio-poweroff)
};

// One register write, read-modify-write under mask unless the mask is all
// ones. address is what the CPU uses at the terminal boundary: a port for
// io, otherwise the mapped virtual address.
struct PowerRegisterWrite
{
    u64 address{};
    u32 value{};
    u32 mask{~u32{0}};
    u8 width{4};
    bool io{};
    bool little_endian{}; // byte-swap on a big-endian CPU (PCI I/O behind a bridge)
};

struct PlatformPowerControls
{
    PowerMechanism poweroff{PowerMechanism::none};
    PowerMechanism reboot{PowerMechanism::none};
    std::array<PowerRegisterWrite, 2> poweroff_writes{};
    usize poweroff_count{};
    std::array<PowerRegisterWrite, 2> reboot_writes{};
    usize reboot_count{};
    u8 psci_conduit{}; // 1 hvc, 2 smc
    u64 gpio_block{};  // mapped GPIO block: direction at +0, data at +8
    u32 gpio_mask{};
    bool gpio_active_low{};
    // Malta: PIIX4 PM function to enable before poweroff_writes (bus 0).
    bool malta_pm_enable{};
    u8 malta_pm_slot{};
    u16 malta_pm_base{};
};

using PowerReportWrite = void (*)(std::string_view text);
// Boot only (before any other CPU or user code): reads the firmware
// description and installs the controls; reports OK_POWER_PLATFORM.
void discover_terminal_power(PowerReportWrite write) noexcept;
void install_platform_power(const PlatformPowerControls& controls) noexcept;
[[nodiscard]] const PlatformPowerControls& platform_power() noexcept;

namespace detail
{

template <typename Backend>
concept TerminalHoldBackend = requires {
    { Backend::disable_interrupts() } noexcept -> std::same_as<void>;
    { Backend::hold_once() } noexcept -> std::same_as<void>;
};

template <TerminalHoldBackend Backend>
[[noreturn]] void terminal_hold() noexcept
{
    for (;;)
    {
        Backend::disable_interrupts();
        Backend::hold_once();
    }
}

template <typename Backend>
concept TerminalPowerBackend = TerminalHoldBackend<Backend> && requires {
    { Backend::halt_supported } -> std::convertible_to<bool>;
    { Backend::reboot_supported } -> std::convertible_to<bool>;
    { Backend::poweroff_supported } -> std::convertible_to<bool>;
    { Backend::preflight_reboot() } noexcept -> std::same_as<Status>;
    { Backend::request_reboot() } noexcept -> std::same_as<Status>;
    { Backend::preflight_poweroff() } noexcept -> std::same_as<Status>;
    { Backend::request_poweroff() } noexcept -> std::same_as<Status>;
    { Backend::hold_forever() } noexcept -> std::same_as<void>;
};

template <TerminalPowerBackend Backend>
bool terminal_supported(SystemPowerAction action) noexcept
{
    return (action == SystemPowerAction::halt && Backend::halt_supported)
           || (action == SystemPowerAction::reboot && Backend::reboot_supported)
           || (action == SystemPowerAction::poweroff && Backend::poweroff_supported);
}

template <TerminalPowerBackend Backend>
Status terminal_preflight(SystemPowerAction action) noexcept
{
    if (action != SystemPowerAction::halt && action != SystemPowerAction::poweroff
        && action != SystemPowerAction::reboot)
    {
        return Status::invalid_argument("invalid terminal power action");
    }
    if (!terminal_supported<Backend>(action))
    {
        return Status::unsupported("terminal power action has no selected backend");
    }
    if constexpr (Backend::reboot_supported)
    {
        if (action == SystemPowerAction::reboot)
        {
            return Backend::preflight_reboot();
        }
    }
    if constexpr (Backend::poweroff_supported)
    {
        if (action == SystemPowerAction::poweroff)
        {
            return Backend::preflight_poweroff();
        }
    }
    return {};
}

template <TerminalPowerBackend Backend>
[[noreturn]] void terminal_dispatch(SystemPowerAction action) noexcept
{
    Backend::disable_interrupts();
    if constexpr (Backend::reboot_supported)
    {
        if (action == SystemPowerAction::reboot)
        {
            static_cast<void>(Backend::request_reboot());
        }
    }
    if constexpr (Backend::poweroff_supported)
    {
        if (action == SystemPowerAction::poweroff)
        {
            static_cast<void>(Backend::request_poweroff());
        }
    }
    Backend::hold_forever();
    // A misbehaving backend cannot resume ordinary kernel work.
    terminal_hold<Backend>();
}

} // namespace detail
} // namespace ok::arch
