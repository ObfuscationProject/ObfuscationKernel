#include "ok/arch/clock.hpp"

#include "clock_counter.hpp"
#include "ok/smp/lock.hpp"
#include "second_reference.hpp"
#include "user_clock.hpp"
#if defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_I386)
#include "x86_common/frequency.hpp"
#endif

#include <atomic>

#if defined(OK_ARCH_TARGET_X86_64)
#include "x86_64/cpu_local.hpp"
#elif defined(OK_ARCH_TARGET_I386) && defined(OK_ARCH_SMP_START)
#include "i386/cpu_local.hpp"
#endif

namespace ok::arch
{
namespace
{

// The shared floor needs lock-free 64-bit atomics. The 32-bit SMP builds
// serialize conversion with clock_lock, including the hardware counter read.
// Initialization takes clock_lock everywhere.
#if defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_RV64)
constexpr bool lock_free_samples = true;
constinit detail::SharedCounterClock clock_state{};
#else
constexpr bool lock_free_samples = false;
constinit detail::CounterClock clock_state{};
#endif
// Serializes initialization (clock_attempted, clock_failure, clock_state's
// set-up) and, on the accumulating profiles, every sample.
constinit smp::RankedSpinLock<smp::LockRank::monotonic_clock> clock_lock{};
bool clock_attempted{};
// Readers on any CPU see the failure once `clock_invalidated` is set; the
// first CPU to fail writes it.
std::atomic<bool> clock_invalidated{};
std::atomic_flag clock_invalidating{};
Status clock_failure{Status::not_initialized("platform clock is not initialized")};

[[nodiscard]] bool invalidated() noexcept
{
    return clock_invalidated.load(std::memory_order_acquire);
}

void fail_clock(Status reason) noexcept
{
    if (clock_invalidating.test_and_set(std::memory_order_acq_rel))
    {
        return;
    }
    vclock::disable();
    clock_failure = reason;
    clock_invalidated.store(true, std::memory_order_release);
}

#if defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_I386)
struct PlatformClock
{
    static constexpr unsigned width = 64;

    static void out8(u16 port, u8 value)
    {
        asm volatile("outb %0, %1" : : "a"(value), "Nd"(port) : "memory");
    }

    static u8 in8(u16 port)
    {
        u8 value;
        asm volatile("inb %1, %0" : "=a"(value) : "Nd"(port) : "memory");
        return value;
    }

    static u64 read()
    {
#if defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_SMP_START)
        // This CPU's TSC, corrected to the boot CPU's at bring-up.
        return execution::x86::clock_counter();
#else
        // CPUID works on both retained PC CPU profiles; i386 does not require
        // SSE2/LFENCE. Serialize older instructions before sampling the TSC.
        u32 a = 0, b, c, d;
        asm volatile("cpuid" : "+a"(a), "=b"(b), "=c"(c), "=d"(d) : : "memory");
        u32 low, high;
        asm volatile("rdtsc" : "=a"(low), "=d"(high) : : "memory");
        return (u64{high} << 32) | low;
#endif
    }

    // One latched read of PIT channel 2 between two TSC samples: the count
    // was latched at some point inside the bracket.
    struct PitRead
    {
        u64 before{}, after{};
        u16 count{};
    };

    static PitRead pit_read()
    {
        PitRead sample{};
        sample.before = read();
        out8(0x43, 0x80); // Latch channel 2.
        const u8 low = in8(0x42);
        const u8 high = in8(0x42);
        sample.after = read();
        sample.count = static_cast<u16>(low | (u16{high} << 8));
        return sample;
    }

    // The tightest bracket of a few consecutive reads, so a vCPU or SMI
    // stall during one read does not move the estimate.
    static PitRead tight_read()
    {
        auto best = pit_read();
        for (unsigned i = 1; i < 8; ++i)
        {
            if (const auto next = pit_read(); next.after - next.before < best.after - best.before)
            {
                best = next;
            }
        }
        return best;
    }

    static Result<u64> frequency()
    {
        if ((x86::cpuid(1).d & (1u << 4)) == 0)
        {
            return Status::unsupported("PC monotonic clock requires TSC");
        }
        const auto hint = x86::advertised_rate(x86::cpuid);
        if (hint.hz && !hint.verify)
        {
            x86::report_rate("OK_TSC", hint);
            return hint.hz;
        }
        constexpr auto window = x86::calibration_window;
        const auto saved = in8(0x61);
        // Gate on, speaker off; the count free-runs from 0xffff.
        out8(0x61, static_cast<u8>((saved & ~u8{2}) | 1));
        out8(0x43, 0xb0); // Channel 2, low/high byte, mode 0, binary.
        out8(0x42, 0xff);
        out8(0x42, 0xff);
        // A vCPU stall can hide wraps. Reject a large gap even if the
        // two endpoints happened to fall in the same reference period.
        Status failure = Status::io_error("PIT reference did not calibrate the TSC");
        // A busy host stalls many windows in a row, and without a clock the
        // system does not start.
        for (unsigned attempt = 0; attempt < 32; ++attempt)
        {
            const auto start = tight_read();
            u32 elapsed = 0;
            u16 previous = start.count;
            u64 last = start.after, widest_gap = 0;
            bool counting = true;
            for (u32 reads = 0; elapsed < window; ++reads)
            {
                const auto sample = pit_read();
                elapsed += static_cast<u16>(previous - sample.count);
                previous = sample.count;
                widest_gap = sample.after - last > widest_gap ? sample.after - last : widest_gap;
                last = sample.after;
                if (reads > 100000000)
                {
                    counting = false;
                    break;
                }
            }
            if (!counting)
            {
                failure = Status::io_error("PIT reference did not count");
                break;
            }
            const auto end = tight_read();
            elapsed += static_cast<u16>(previous - end.count);
            widest_gap = end.after - last > widest_gap ? end.after - last : widest_gap;
            const u64 start_mid = start.before + (start.after - start.before) / 2;
            const u64 end_mid = end.before + (end.after - end.before) / 2;
            const u64 spans = (start.after - start.before) + (end.after - end.before);
            auto rate = x86::measured_rate(end_mid - start_mid, elapsed, widest_gap, spans, hint);
            if (rate.hz)
            {
                out8(0x61, saved);
                x86::report_rate("OK_TSC", rate);
                return rate.hz;
            }
        }
        out8(0x61, saved);
        return failure;
    }
};
#elif defined(OK_ARCH_TARGET_AARCH64)
struct PlatformClock
{
    static constexpr unsigned width = 64;

    static u64 read()
    {
        u64 counter;
        asm volatile("isb; mrs %0, cntvct_el0" : "=r"(counter) : : "memory");
        return counter;
    }

    static Result<u64> frequency()
    {
        u64 value;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
        return value;
    }
};
#elif defined(OK_ARCH_TARGET_ARM32)
struct PlatformClock
{
    static constexpr unsigned width = 64;

    static u64 read()
    {
        u32 low, high;
        asm volatile("isb; mrrc p15, 0, %0, %1, c14" : "=r"(low), "=r"(high) : : "memory");
        return (u64{high} << 32) | low; // CNTPCT, not the optional PMU counter.
    }

    static Result<u64> frequency()
    {
        u32 value;
        asm volatile("mrc p15, 0, %0, c14, c0, 0" : "=r"(value));
        return u64{value};
    }
};
#elif defined(OK_ARCH_TARGET_RV64) || defined(OK_ARCH_TARGET_RV32)
struct PlatformClock
{
    static constexpr unsigned width = 64;

    static u64 read()
    {
        // QEMU virt CLINT/ACLINT mtime. RV32 needs a stable split-word read.
        auto* counter = reinterpret_cast<volatile u32*>(uptr{0x0200bff8});
        u32 high, low, checked;
        do
        {
            high = counter[1];
            low = counter[0];
            checked = counter[1];
        } while (high != checked);
        return (u64{high} << 32) | low;
    }

    static Result<u64> frequency()
    {
        // QEMU virt's /cpus/timebase-frequency, also used by native preemption.
        return u64{10000000};
    }
};
#elif defined(OK_ARCH_TARGET_LOONGARCH64)
struct PlatformClock
{
    static constexpr unsigned width = 64;

    static u64 read()
    {
        u64 counter, cpu;
        asm volatile("rdtime.d %0, %1" : "=r"(counter), "=r"(cpu) : : "memory");
        return counter;
    }

    static Result<u64> frequency()
    {
        u64 base, ratio, index = 4;
        asm volatile("cpucfg %0, %1" : "=r"(base) : "r"(index));
        index = 5;
        asm volatile("cpucfg %0, %1" : "=r"(ratio) : "r"(index));
        const auto denominator = (ratio >> 16) & 0xffff;
        const auto numerator = ratio & 0xffff;
        base &= 0xffffffff;
        if (!base || !numerator || !denominator)
        {
            return Status::unsupported("LoongArch constant-clock frequency is unavailable");
        }
        return base * numerator / denominator;
    }
};
#elif defined(OK_ARCH_TARGET_MIPS) || defined(OK_ARCH_TARGET_MIPS64)
struct PlatformClock
{
    static constexpr unsigned width = 32;

    static u64 read()
    {
        u32 counter;
        asm volatile("mfc0 %0, $9" : "=r"(counter));
        return counter;
    }

    static u8 rtc(u8 index)
    {
        // Malta GT64120 PCI I/O aperture, uncached KSEG1, byte-wide ISA RTC.
        constexpr uptr io = static_cast<uptr>(static_cast<__INTPTR_TYPE__>(-1207959552LL)); // 0xb8000000
        *reinterpret_cast<volatile u8*>(io + 0x70) = index;
        asm volatile("sync" : : : "memory");
        return *reinterpret_cast<volatile u8*>(io + 0x71);
    }

    // The chip's update flag and seconds; never written here.
    struct Rtc
    {
        bool binary;

        u32 count() const
        {
            return static_cast<u32>(read());
        }

        bool updating() const
        {
            return (rtc(0x0a) & 0x80) != 0;
        }

        u8 second() const
        {
            const u8 value = rtc(0x00);
            return binary ? value : static_cast<u8>((value >> 4) * 10 + (value & 0x0f));
        }
    };

    static Result<u64> frequency()
    {
        // Do not alter the RTC or assume Count is CPU clock / 2.
        const u8 control = rtc(0x0b);
        if ((control & 0x80) != 0)
        {
            return Status::io_error("Malta RTC reference is unavailable");
        }
        Rtc chip{(control & 0x04) != 0};
        const u32 ticks = detail::SecondReference<Rtc>{chip}.frequency();
        if (ticks == 0)
        {
            return Status::io_error("Malta RTC reference gave no verified second");
        }
        return u64{ticks};
    }
};
#elif defined(OK_ARCH_TARGET_PPC)
struct PlatformClock
{
    static constexpr unsigned width = 64;

    static u64 read()
    {
        u32 high, low, checked;
        do
        {
            asm volatile("mfspr %0, 269; mfspr %1, 268; mfspr %2, 269"
                         : "=r"(high), "=r"(low), "=r"(checked)
                         :
                         : "memory");
        } while (high != checked);
        return (u64{high} << 32) | low;
    }

    static Result<u64> frequency()
    {
        // QEMU ppce500 /cpus/PowerPC,8544@0/timebase-frequency. This is a
        // retained board contract, not a frequency claim for arbitrary e500s.
        return u64{400000000};
    }
};
#else
#error "A platform clock backend is required for every retained architecture"
#endif

} // namespace

Status initialize_clock()
{
    const smp::RankedSpinLock<smp::LockRank::monotonic_clock>::Guard guard(clock_lock);
    if (invalidated())
    {
        return clock_failure;
    }
    if (clock_state.initialized())
    {
        return Status::success();
    }
    if (clock_attempted)
    {
        return clock_failure;
    }
    clock_attempted = true;
    auto frequency = PlatformClock::frequency();
    if (!frequency)
    {
        return clock_failure = frequency.status();
    }
    vclock::boot_counter = PlatformClock::read();
    return clock_failure = clock_state.initialize(frequency.value(), vclock::boot_counter, PlatformClock::width);
}

u64 detail::read_clock_counter()
{
    return PlatformClock::read();
}

[[gnu::always_inline]] static inline Result<u64> sample_clock(u64* origin)
{
    if (invalidated())
    {
        return clock_failure;
    }
    if (!clock_state.initialized())
    {
        return clock_failure;
    }
    auto sample = [origin]() __attribute__((always_inline))
    {
        const auto counter = PlatformClock::read();
        if (origin)
        {
            *origin = counter;
        }
        auto result = origin ? clock_state.at_counter(counter) : clock_state.sample(counter);
        if (!result)
        {
            fail_clock(result.status());
        }
#if defined(OK_ARCH_TARGET_MIPS) || defined(OK_ARCH_TARGET_MIPS64)
        else if (auto* page = vclock::published.load(std::memory_order_acquire))
        {
            // Count wraps in seconds. Carry the fractional numerator too.
            page->base(counter, clock_state.frequency(), result.value(), clock_state.remainder());
        }
#endif
        return result;
    };
    if constexpr (lock_free_samples)
    {
        return sample();
    }
    const smp::RankedSpinLock<smp::LockRank::monotonic_clock>::Guard guard(clock_lock);
    return sample();
}

u64 accounting_nanoseconds() noexcept
{
    const auto now = sample_clock(nullptr);
    return now ? now.value() : 0;
}

Result<u64> monotonic_nanoseconds()
{
    return sample_clock(nullptr);
}

Result<u64> detail::monotonic_at_counter(u64& counter)
{
    return sample_clock(&counter);
}

Result<time::MonotonicPoint> monotonic_sample()
{
    auto value = monotonic_nanoseconds();
    if (!value)
    {
        return value.status();
    }
    // There is exactly one successful counter epoch per boot; no restart API.
    return time::MonotonicPoint{value.value(), 1};
}

void invalidate_clock()
{
    fail_clock(Status::io_error("platform clock continuity invalidated"));
}

Status clock_status()
{
    return invalidated() || !clock_state.initialized() ? clock_failure : Status::success();
}

u64 clock_resolution_ns()
{
    return invalidated() ? 0 : clock_state.resolution();
}

u64 clock_frequency()
{
    return invalidated() ? 0 : clock_state.frequency();
}

} // namespace ok::arch
