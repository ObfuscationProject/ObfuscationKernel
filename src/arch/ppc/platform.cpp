#include "ok/interrupt/platform.hpp"

#include "../../interrupt/console_ring.hpp"
#include "ok/core/types.hpp"

namespace
{

constexpr ok::uptr uart_primary_base = 0xe0004500;
constexpr ok::uptr uart_secondary_base = 0xe0004600;
constexpr ok::u8 uart_lsr_data_ready = 1u << 0;
constexpr ok::u8 uart_lsr_tx_empty = 1u << 5;
bool uart_secondary_enabled = true;

volatile ok::u8& mmio8(ok::uptr address)
{
    return *reinterpret_cast<volatile ok::u8*>(address);
}

void uart_write_char_at(ok::uptr base, char value, bool required)
{
    const auto lsr = base + 0x05;
    if (!required && !uart_secondary_enabled)
    {
        return;
    }
    if (required)
    {
        if (!ok::interrupt::console_tx_ready(
                [&] { return (mmio8(lsr) & uart_lsr_tx_empty) != 0; },
                ok::native_shutdown_pending
            ))
        {
            return;
        }
    }
    else
    {
        bool ready = false;
        for (ok::usize attempt = 0; attempt < 100000; ++attempt)
        {
            if ((mmio8(lsr) & uart_lsr_tx_empty) != 0)
            {
                ready = true;
                break;
            }
        }
        if (!ready)
        {
            uart_secondary_enabled = false;
            return;
        }
    }
    mmio8(base) = static_cast<ok::u8>(value);
}

void uart_write_char(char value)
{
    if (value == '\n')
    {
        uart_write_char('\r');
    }
    uart_write_char_at(uart_primary_base, value, true);
    uart_write_char_at(uart_secondary_base, value, false);
}

} // namespace

extern "C" void ok_platform_console_init()
{
}

extern "C" void ok_platform_console_write_char(char value)
{
    uart_write_char(value);
}

extern "C" void ok_platform_display_clear()
{
}

extern "C" void ok_platform_display_write_char(char)
{
}

extern "C" void ok_platform_display_gui_pixel(ok::u32, ok::u32, ok::u32, ok::u32, ok::u32)
{
}

extern "C" void ok_platform_display_debug_marker()
{
}

extern "C" void ok_platform_debug_exit(ok::u32)
{
}

extern "C" void ok_platform_halt()
{
    asm volatile("nop" ::: "memory");
}

extern "C" void ok_platform_poll_idle()
{
    asm volatile("nop" ::: "memory");
}

extern "C" int ok_platform_input_poll()
{
    return -1;
}

namespace
{
// DUART receive bytes the MPIC source 42 bottom half moved out of the UART.
constexpr ok::interrupt::IrqLine uart_irq = 42;
constinit ok::interrupt::ConsoleRing<256> uart_ring{};

int read_uart()
{
    constexpr ok::uptr uart_lsr = uart_primary_base + 0x05;
    if ((mmio8(uart_lsr) & uart_lsr_data_ready) == 0)
    {
        return -1;
    }
    return static_cast<int>(mmio8(uart_primary_base));
}

// The line is level: a full ring turns the received-data interrupt off until
// the console has drained the backlog.
void quiet_uart(bool quiet)
{
    mmio8(uart_primary_base + 0x01) = quiet ? 0x00 : 0x01;
}

void uart_interrupt(void*, ok::interrupt::IrqLine)
{
    uart_ring.fill(read_uart, quiet_uart);
}
} // namespace

extern "C" ok::Status ok_platform_bind_irqs()
{
    if (auto status =
            ok::interrupt::bind_platform_irq(uart_irq, ok::interrupt::IrqTrigger::level, uart_interrupt, nullptr);
        !status.ok())
    {
        return status;
    }
    mmio8(uart_primary_base + 0x01) = 0x01; // Received-data-available interrupt.
    ok::interrupt::drive_events(ok::interrupt::EventSource::console);
    ok::interrupt::drive_events(ok::interrupt::EventSource::input); // No input device to poll.
    return ok::Status::success();
}

extern "C" int ok_platform_console_poll()
{
    return uart_ring.take(read_uart, quiet_uart);
}
