#pragma once

#include "ok/core/types.hpp"

namespace ok::arch::x86
{
struct Cpuid
{
    u32 a{}, b{}, c{}, d{};
};

inline Cpuid cpuid(u32 leaf)
{
    Cpuid r{};
    asm volatile("cpuid" : "=a"(r.a), "=b"(r.b), "=c"(r.c), "=d"(r.d) : "a"(leaf), "c"(0u) : "memory");
    return r;
}

struct Rate
{
    u64 hz{};
    const char* source{};
    bool verify{};
    u64 error_ppm{}; // Measurement uncertainty. Firmware accuracy is unknown.
};

constexpr u64 pit_hz = 1'193'182;
constexpr u32 calibration_window = 23864; // 20 ms, well short of a channel 2 wrap.

constexpr bool plausible(u64 hz)
{
    return hz >= 1'000'000 && hz <= 18'000'000'000;
}

// TCG provides a common virtual timebase even without the invariant flag.
inline bool user_tsc(auto query, u32 started, uptr cr4)
{
    const auto features = query(1);
    if (started != 1 || (cr4 & 4) || !(features.d & (1u << 26)) || !(features.d & (1u << 4)))
    {
        return false;
    }
    if (query(0x80000000).a >= 0x80000007 && (query(0x80000007).d & 256))
    {
        return true;
    }
    if (!(features.c & (1u << 31)))
    {
        return false;
    }
    const auto vendor = query(0x40000000);
    return vendor.b == 0x54474354 && vendor.c == 0x43544743 && vendor.d == 0x47435447;
}

inline Rate advertised_rate(auto query)
{
    const auto limit = query(0).a;
    if (limit >= 0x15)
    {
        const auto [den, num, crystal, unused] = query(0x15);
        if (den && num && crystal)
        {
            const u64 hz = u64{crystal} * num / den;
            if (plausible(hz))
            {
                return {hz, "cpuid.15"};
            }
        }
    }
    if (query(1).c & (1u << 31))
    {
        const auto maximum = query(0x40000000).a;
        if (maximum >= 0x40000010 && maximum < 0x40000100)
        {
            const u64 hz = u64{query(0x40000010).a} * 1000;
            if (plausible(hz))
            {
                return {hz, "hypervisor.10"};
            }
        }
    }
    // Base MHz is only a hint. Check it against the measured interval.
    if (limit >= 0x16)
    {
        const u64 hz = (query(0x16).a & 0xffffu) * 1'000'000ULL;
        if (plausible(hz))
        {
            return {hz, "cpuid.16", true};
        }
    }
    return {};
}

inline Rate measured_rate(u64 cycles, u32 ticks, u64 gap, u64 brackets, Rate hint)
{
    if (ticks < calibration_window || ticks > 2 * calibration_window || !cycles || cycles > ~u64{0} / pit_hz
        || gap > cycles / 2 || brackets > cycles / 100)
    {
        return {};
    }
    const auto hz = cycles * pit_hz / ticks;
    if (!plausible(hz))
    {
        return {};
    }
    // One reference tick plus the uncertainty of the two midpoints.
    const auto ppm = (1'000'000 + ticks - 1) / ticks + (brackets * 500'000 + cycles - 1) / cycles;
    if (hint.hz)
    {
        const auto delta = hz > hint.hz ? hz - hint.hz : hint.hz - hz;
        if (delta * 1'000'000 <= hz * ppm)
        {
            return {hint.hz, hint.source, false, ppm + (delta * 1'000'000 + hz - 1) / hz};
        }
    }
    return {hz, "pit.2", false, ppm};
}

extern "C" void ok_platform_console_write_char(char) __attribute__((weak));

inline void report_rate(const char* name, Rate rate)
{
    if (!ok_platform_console_write_char)
    {
        return;
    }
    const auto print = [](const char* p)
    {
        while (*p)
        {
            ok_platform_console_write_char(*p++);
        }
    };
    const auto number = [&](u64 value)
    {
        char digits[21]{};
        auto p = digits + 20;
        do
        {
            *--p = static_cast<char>('0' + value % 10);
            value /= 10;
        } while (value);
        print(p);
    };
    print(name);
    print(" source=");
    print(rate.source);
    print(" hz=");
    number(rate.hz);
    print(" error_ppm=");
    if (rate.error_ppm)
    {
        number(rate.error_ppm);
    }
    else
    {
        print("unknown");
    }
    print("\n");
}
} // namespace ok::arch::x86
