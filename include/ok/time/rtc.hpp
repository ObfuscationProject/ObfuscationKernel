#pragma once

#include "ok/time/epoch.hpp"

#include <concepts>

namespace ok::time
{

template <typename Bus>
concept RtcReadBus = requires(Bus& bus, u32 offset) {
    { bus.read(offset) } -> std::same_as<u32>;
};

// Only the plain ARM PL031 retained by QEMU virt, never ST calendar variants.
template <RtcReadBus Bus>
[[nodiscard]] Result<EpochReading> read_pl031(Bus& bus)
{
    constexpr u32 identity[]{0x31, 0x10, 0x04, 0x00, 0x0d, 0xf0, 0x05, 0xb1};
    for (u32 index = 0; index < 8; ++index)
    {
        // PID2 high nibble is the revision; the ARM designer low nibble is 4.
        if ((bus.read(0xfe0 + 4 * index) & (index == 2 ? 0x0fu : ~u32{0})) != identity[index])
        {
            return Status::unsupported("plain ARM PL031 identity is unavailable");
        }
    }
    if (!(bus.read(0x0c) & 1))
    {
        return Status::io_error("PL031 counter is disabled");
    }
    const auto seconds = bus.read(0);
    if (!(bus.read(0x0c) & 1))
    {
        return Status::io_error("PL031 counter stopped during read");
    }
    return EpochReading{{static_cast<i64>(seconds), 0}, EpochSource::pl031, nanoseconds_per_second};
}

// LOW latches HIGH. Both accesses stay byte-order-correct 32-bit device reads.
template <RtcReadBus Bus>
[[nodiscard]] Result<EpochReading> read_goldfish(Bus& bus)
{
    const u32 low = bus.read(0);
    const u32 high = bus.read(4);
    const u64 value = (u64{high} << 32) | low;
    return EpochReading{
        {static_cast<i64>(value / nanoseconds_per_second), static_cast<u32>(value % nanoseconds_per_second)},
        EpochSource::goldfish,
        1
    };
}

template <RtcReadBus Bus>
[[nodiscard]] Result<EpochReading> read_ls7a(Bus& bus)
{
    constexpr u32 enabled = (1u << 11) | (1u << 8);
    const auto running = [](u32 control) { return control != ~u32{0} && (control & enabled) == enabled; };
    auto control = bus.read(0x40);
    // Direct kernel boot leaves TOY gated even when QEMU has a UTC base.
    if constexpr (requires { bus.write(0x40, control); })
    {
        if ((control & enabled) != enabled)
        {
            bus.write(0x40, control | enabled);
            control = bus.read(0x40);
        }
    }
    if (!running(control))
    {
        return Status::unsupported("LS7A TOY oscillator is not enabled");
    }
    for (unsigned attempt = 0; attempt < 64; ++attempt)
    {
        const auto year = bus.read(0x30);
        const auto calendar = bus.read(0x2c) & ~u32{15};
        const auto checked_year = bus.read(0x30);
        const auto checked_calendar = bus.read(0x2c) & ~u32{15};
        if (!running(bus.read(0x40)))
        {
            return Status::io_error("LS7A TOY oscillator stopped during read");
        }
        if (year != checked_year || calendar != checked_calendar)
        {
            continue;
        }
        if (year > 8099)
        {
            return Status::overflow("LS7A calendar year exceeds supported domain");
        }
        if (year < 70)
        {
            return Status::invalid_argument("LS7A date is before the UNIX epoch");
        }
        auto epoch = calendar_epoch(
            {year + 1900,
             calendar >> 26,
             (calendar >> 21) & 31,
             (calendar >> 16) & 31,
             (calendar >> 10) & 63,
             (calendar >> 4) & 63}
        );
        if (!epoch)
        {
            return epoch.status();
        }
        return EpochReading{epoch.value(), EpochSource::ls7a, nanoseconds_per_second};
    }
    return Status::io_error("LS7A TOY snapshot did not stabilize");
}

// The first of the hundred years a two-digit year stands for when the platform
// names no century register: 70..99 are 1970..1999 and 00..69 are 2000..2069.
inline constexpr u32 mc146818_window_first_year = 1970;

// CMOS RAM starts after the clock's registers; bit 7 of the index port is the
// PC's NMI mask.
[[nodiscard]] constexpr bool mc146818_century_index(u32 index)
{
    return index >= 0x0e && index < 0x80;
}

// The MC146818 and its PC descendants through their index/data pair, whose
// offsets are the CMOS indexes. century_index is the CMOS byte the platform
// says holds the century (the ACPI FADT's CENTURY field), 0 for none: the year
// then falls in the window above. A named century is never replaced by the
// window: one that is not a century is a refusal. The clock keeps UTC.
template <RtcReadBus Bus>
[[nodiscard]] Result<EpochReading> read_mc146818(Bus& bus, u32 century_index)
{
    constexpr u32 status_a = 0x0a, status_b = 0x0b, status_d = 0x0d;
    static constexpr u32 calendar_registers[]{0x00, 0x02, 0x04, 0x07, 0x08, 0x09, status_b};
    constexpr usize fields = sizeof(calendar_registers) / sizeof(calendar_registers[0]) + 1;

    struct Snapshot
    {
        u32 value[fields]{};
        bool operator==(const Snapshot&) const = default;
    };

    if (century_index && !mc146818_century_index(century_index))
    {
        return Status::invalid_argument("MC146818 century index is outside CMOS RAM");
    }
    // 11x holds the divider in reset; an absent device floats high.
    if ((bus.read(status_a) & 0x60) == 0x60)
    {
        return Status::io_error("MC146818 divider is held in reset");
    }
    if (!(bus.read(status_d) & 0x80))
    {
        return Status::io_error("MC146818 lost power since it was set");
    }
    // An update takes at most 2.3 ms; one access to the device about 1 us.
    const auto settled = [&bus]
    {
        for (u32 poll = 0; poll < 65536; ++poll)
        {
            if (!(bus.read(status_a) & 0x80))
            {
                return true;
            }
        }
        return false;
    };
    const auto sample = [&bus, century_index]
    {
        Snapshot result{};
        for (usize index = 0; index + 1 < fields; ++index)
        {
            result.value[index] = bus.read(calendar_registers[index]) & 0xff;
        }
        result.value[fields - 1] = century_index ? bus.read(century_index) & 0xff : 0;
        return result;
    };
    for (unsigned attempt = 0; attempt < 64; ++attempt)
    {
        if (!settled())
        {
            return Status::io_error("MC146818 update does not finish");
        }
        const auto first = sample();
        if (!settled())
        {
            return Status::io_error("MC146818 update does not finish");
        }
        if (first != sample())
        {
            continue;
        }
        const u32 mode = first.value[6];
        if (mode & 0x80)
        {
            return Status::io_error("MC146818 updates are inhibited");
        }
        const bool binary = (mode & 0x04) != 0, hours_24 = (mode & 0x02) != 0;
        bool valid = true;
        const auto decode = [binary, &valid](u32 raw)
        {
            if (binary)
            {
                return raw;
            }
            valid = valid && (raw & 15) <= 9 && (raw >> 4) <= 9;
            return (raw >> 4) * 10 + (raw & 15);
        };
        const bool afternoon = !hours_24 && (first.value[2] & 0x80);
        u32 hour = decode(hours_24 ? first.value[2] : first.value[2] & 0x7f);
        if (!hours_24)
        {
            valid = valid && hour >= 1 && hour <= 12;
            hour = hour % 12 + (afternoon ? 12 : 0);
        }
        u32 year = decode(first.value[5]);
        valid = valid && year <= 99;
        if (century_index)
        {
            const u32 century = decode(first.value[7]);
            valid = valid && century >= 19 && century <= 99;
            year += century * 100;
        }
        else
        {
            year += year < mc146818_window_first_year % 100 ? 2000 : 1900;
        }
        const Calendar calendar{
            year,
            decode(first.value[4]),
            decode(first.value[3]),
            hour,
            decode(first.value[1]),
            decode(first.value[0])
        };
        if (!valid)
        {
            return Status::invalid_argument("MC146818 holds an impossible date or time");
        }
        auto epoch = calendar_epoch(calendar);
        if (!epoch)
        {
            return epoch.status();
        }
        if (epoch.value().seconds < 0)
        {
            return Status::invalid_argument("MC146818 date is before the UNIX epoch");
        }
        return EpochReading{epoch.value(), EpochSource::mc146818, nanoseconds_per_second};
    }
    return Status::io_error("MC146818 snapshot did not stabilize");
}

} // namespace ok::time
