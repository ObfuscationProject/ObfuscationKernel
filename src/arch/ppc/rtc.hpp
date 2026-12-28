#pragma once

#include "../../boot/fdt_rtc.hpp"
#include "ok/time/epoch.hpp"

namespace ok::arch::ppc
{

struct Ds1338Registers
{
    u8 bytes[8]{};
    bool operator==(const Ds1338Registers&) const = default;

    bool stopped() const
    {
        return (bytes[0] & 0x80) || (bytes[7] & 0x20); // CH or OSF
    }
};

template <typename Bus>
concept MpcI2cBus = requires(Bus& bus, u32 offset, u8 value) {
    { bus.read(offset) } -> std::same_as<u8>;
    { bus.write(offset, value) } -> std::same_as<void>;
};

// The ppce500 MPC controller has one byte of receive lookahead.
template <MpcI2cBus Bus>
[[nodiscard]] Status ds1338_snapshot(Bus& bus, Ds1338Registers& snapshot)
{
    constexpr u32 control = 0x08, status = 0x0c, data = 0x10;
    constexpr u8 enable = 0x80, master = 0x20, transmit = 0x10, nack = 0x08, restart = 0x04;
    constexpr u8 complete = 0x80, busy = 0x20, lost = 0x10, pending = 0x02, unacknowledged = 0x01;
    constexpr u8 address = boot::ds1338_address << 1;
    if (bus.read(status) & busy)
    {
        return Status::unsupported("MPC I2C controller unavailable or busy");
    }
    const auto wait_byte = [&bus](bool sending)
    {
        for (unsigned poll = 0; poll < 4096; ++poll)
        {
            const u8 state = bus.read(status);
            if ((state & lost) || !(state & busy) || (sending && (state & unacknowledged)))
            {
                return false;
            }
            if (state & pending)
            {
                bus.write(status, state & ~pending);
                return (state & complete) != 0;
            }
        }
        return false;
    };
    const auto send = [&](u8 byte)
    {
        bus.write(data, byte);
        return wait_byte(true);
    };

    bus.write(control, enable);
    bus.write(status, 0);
    bus.write(control, enable | master | transmit);
    // Select seconds, then request a fresh latched calendar at repeated START.
    if (!send(address) || !send(0))
    {
        bus.write(control, enable);
        return Status::unsupported("DS1338 register selection failed");
    }
    bus.write(control, enable | master | transmit | restart);
    if (!send(address | 1))
    {
        bus.write(control, enable);
        return Status::unsupported("DS1338 read address failed");
    }
    bus.write(control, enable | master);
    static_cast<void>(bus.read(data)); // Prime reception.
    constexpr usize count = sizeof(snapshot.bytes);
    for (usize i = 0; i < count; ++i)
    {
        if (!wait_byte(false))
        {
            bus.write(control, enable);
            return Status::io_error("DS1338 receive failed");
        }
        if (i == count - 2)
        {
            bus.write(control, enable | master | nack);
        }
        if (i == count - 1)
        {
            bus.write(control, enable); // STOP before draining the final byte.
        }
        snapshot.bytes[i] = bus.read(data);
    }
    return Status::success();
}

[[nodiscard]] inline Result<time::EpochReading> decode_ds1338(const Ds1338Registers& snapshot)
{
    const auto& [seconds, minutes, hours, weekday, day, month, year, control] = snapshot.bytes;
    if (snapshot.stopped())
    {
        return Status::io_error("DS1338 oscillator halted or lost time");
    }
    if ((hours & 0x80) || (control & 0x4c))
    {
        return Status::invalid_argument("DS1338 reserved bits set");
    }
    const auto bcd = [](u8 byte) -> u32
    {
        if ((byte & 15) > 9 || (byte >> 4) > 9)
        {
            return 100; // Outside every field, including the two-digit year.
        }
        return (byte >> 4) * 10 + (byte & 15);
    };
    const auto year_offset = bcd(year);
    if (year_offset > 99)
    {
        return Status::invalid_argument("invalid DS1338 year");
    }
    const bool twelve_hour = hours & 0x40;
    u32 hour = bcd(twelve_hour ? hours & 0x1f : hours);
    if (twelve_hour)
    {
        if (!hour || hour > 12)
        {
            return Status::invalid_argument("invalid DS1338 12-hour time");
        }
        hour = hour % 12 + ((hours & 0x20) ? 12 : 0);
    }
    auto epoch = time::calendar_epoch({2000 + year_offset, bcd(month), bcd(day), hour, bcd(minutes), bcd(seconds)});
    if (!epoch)
    {
        return epoch.status();
    }
    // QEMU numbers Sunday as 1. A wrapped year can still look like valid BCD.
    if (weekday != 1 + (epoch.value().seconds / 86400 + 4) % 7)
    {
        return Status::invalid_argument("DS1338 weekday disagrees with date");
    }
    return time::EpochReading{epoch.value(), time::EpochSource::ds1338, time::nanoseconds_per_second};
}

template <MpcI2cBus Bus>
[[nodiscard]] Result<time::EpochReading> read_ds1338(Bus& bus)
{
    Ds1338Registers previous{};
    for (unsigned attempt = 0; attempt < 8; ++attempt)
    {
        Ds1338Registers current{};
        if (auto status = ds1338_snapshot(bus, current); !status)
        {
            return status;
        }
        // Never retry past an oscillator failure, even at rollover.
        if (current.stopped() || (attempt && previous == current))
        {
            return decode_ds1338(current);
        }
        previous = current;
    }
    return Status::io_error("DS1338 snapshot did not stabilize");
}

} // namespace ok::arch::ppc
