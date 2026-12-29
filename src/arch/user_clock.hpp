#pragma once

#include "ok/arch/execution.hpp"
#include "ok/time/realtime_clock.hpp"

#include <atomic>

namespace ok::arch::vclock
{
constexpr uptr data_address = execution::user_end - 2 * execution::page_size;
constexpr uptr code_address = data_address - execution::page_size;

constexpr bool overlaps(uptr address, usize length)
{
    return length && address < data_address + execution::page_size
           && (address >= code_address || length > code_address - address);
}

// Only word accesses, including on the split-counter profiles. There is
// one writer under realtime_lock (on Malta the only CPU also rebases Count).
struct Pair
{
    u32 low{}, high{};

    [[gnu::always_inline]] u64 get() const
    {
        return (u64{__atomic_load_n(&high, __ATOMIC_RELAXED)} << 32) | __atomic_load_n(&low, __ATOMIC_RELAXED);
    }

    void set(u64 value)
    {
        __atomic_store_n(&low, static_cast<u32>(value), __ATOMIC_RELAXED);
        __atomic_store_n(&high, static_cast<u32>(value >> 32), __ATOMIC_RELAXED);
    }
};

struct Data
{
    u32 sequence{}, disabled{};
    Pair origin{}, frequency{}, seconds{}, fraction{}, remainder{};
    Pair wall_seconds{}, wall_fraction{};
    u32 wall_valid{};

    void update(auto write)
    {
        const auto seq = __atomic_load_n(&sequence, __ATOMIC_RELAXED);
        __atomic_store_n(&sequence, seq + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        write();
        __atomic_store_n(&sequence, seq + 2, __ATOMIC_RELEASE);
    }

    void disable()
    {
        __atomic_store_n(&disabled, 1u, __ATOMIC_RELEASE);
    }

    void base(u64 counter, u64 hz, u64 elapsed = 0, u64 rem = 0)
    {
        update(
            [&]
            {
                origin.set(counter);
                frequency.set(hz);
                seconds.set(elapsed / time::nanoseconds_per_second);
                fraction.set(elapsed % time::nanoseconds_per_second);
                remainder.set(rem);
            }
        );
    }

    void set_wall(time::EpochTime value, u64 ns)
    {
        constexpr u64 unit = time::nanoseconds_per_second;
        const u64 borrow = value.nanoseconds < ns % unit;
        const u64 whole = ns / unit + borrow;
        update(
            [&]
            {
                const bool usable = value.seconds >= 0 && static_cast<u64>(value.seconds) >= whole;
                wall_seconds.set(static_cast<u64>(value.seconds) - whole);
                wall_fraction.set(value.nanoseconds + borrow * unit - ns % unit);
                __atomic_store_n(&wall_valid, usable ? 1u : 0u, __ATOMIC_RELAXED);
            }
        );
    }
};

static_assert(sizeof(Data) <= execution::page_size);

inline constinit u64 boot_counter{};
inline constinit std::atomic<Data*> published{};

inline void disable()
{
    if (auto* data = published.load(std::memory_order_acquire))
    {
        data->disable();
    }
}

// No out-of-line division helpers in the copied text on a 32-bit ISA.
template <bool Wide>
[[gnu::always_inline]] inline u64 divide(u64 value, u64 hz, u64& rem)
{
    if constexpr (Wide)
    {
        rem = value % hz;
        return value / hz;
    }
    u64 quotient = 0;
    rem = 0;
    for (unsigned bit = 0; bit < 64; ++bit)
    {
        rem = (rem << 1) | (value >> 63);
        value <<= 1;
        quotient <<= 1;
        if (rem >= hz)
        {
            rem -= hz;
            ++quotient;
        }
    }
    return quotient;
}

template <bool Narrow, bool Wide = sizeof(uptr) == 8, typename Word, typename Counter>
[[gnu::always_inline]] inline int read(const Data& data, unsigned id, Word* result, Counter counter)
{
    // musl retries via the ordinary call on errors other than EINVAL.
    constexpr int fallback = -38;
    const auto seq = __atomic_load_n(&data.sequence, __ATOMIC_ACQUIRE);
    if ((seq & 1) || id > 1 || !result || __atomic_load_n(&data.disabled, __ATOMIC_ACQUIRE))
    {
        return fallback;
    }
    const u64 hz = data.frequency.get();
    const auto start = data.origin.get();
    u64 seconds = Narrow ? data.seconds.get() : 0, fraction = Narrow ? data.fraction.get() : 0;
    const u64 remainder = Narrow ? data.remainder.get() : 0;
    u64 offset_seconds = 0, offset_fraction = 0;
    if (!id)
    {
        if (!__atomic_load_n(&data.wall_valid, __ATOMIC_RELAXED))
        {
            return fallback;
        }
        offset_seconds = data.wall_seconds.get();
        offset_fraction = data.wall_fraction.get();
    }
    const auto raw = counter();
    const u64 delta = Narrow ? static_cast<u32>(raw - start) : raw - start;
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if (__atomic_load_n(&data.sequence, __ATOMIC_RELAXED) != seq || __atomic_load_n(&data.disabled, __ATOMIC_RELAXED)
        || !hz || (!Wide && hz > 0xffffffffu) || delta >> (Narrow ? 31 : 63))
    {
        return fallback;
    }
    constexpr u32 unit = 1000000000;
    u64 rem{};
    seconds += divide<Wide>(delta, hz, rem);
    const u64 product = Wide ? rem * unit : u64{static_cast<u32>(rem)} * unit;
    fraction += divide<Wide>(product + remainder, hz, rem);
    if (fraction >= unit)
    {
        ++seconds;
        fraction -= unit;
    }
    if (seconds > ~u64{0} / unit || (seconds == ~u64{0} / unit && fraction > ~u64{0} % unit))
    {
        return fallback;
    }
    seconds += offset_seconds;
    fraction += offset_fraction;
    if (fraction >= unit)
    {
        ++seconds;
        fraction -= unit;
    }
    if (seconds > (sizeof(Word) == 4 ? 0x7fffffffULL : 0x7fffffffffffffffULL))
    {
        return fallback;
    }
    result[0] = static_cast<Word>(seconds);
    result[1] = static_cast<Word>(fraction);
    return 0;
}
} // namespace ok::arch::vclock
