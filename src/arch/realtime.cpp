#include "ok/arch/realtime.hpp"

#include "ok/arch/clock.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/time/rtc.hpp"
#include "user_clock.hpp"

#if defined(OK_ARCH_TARGET_LOONGARCH64) || defined(OK_ARCH_TARGET_PPC)
#include "platform_rtc.hpp"
#endif

#if defined(OK_ARCH_TARGET_PPC)
#include "ppc/rtc.hpp"
#endif

namespace ok::arch
{
namespace
{

// The anchors change from any CPU (clock_settime, a continuity failure), so
// every access holds realtime_lock. A reading takes its monotonic sample
// inside the lock, so samples reach the anchors in increasing order.
time::RealtimeClock clock{};
constinit smp::RankedSpinLock<smp::LockRank::realtime_clock> realtime_lock{};
using RealtimeGuard = smp::RankedSpinLock<smp::LockRank::realtime_clock>::Guard;

#if defined(OK_ARCH_TARGET_LOONGARCH64) || defined(OK_ARCH_TARGET_PPC)
constinit uptr rtc_base{};
#endif

#if defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_ARM32) || defined(OK_ARCH_TARGET_RV32)                   \
    || defined(OK_ARCH_TARGET_RV64) || defined(OK_ARCH_TARGET_LOONGARCH64)
struct DeviceBus
{
    uptr base;

#if defined(OK_ARCH_TARGET_LOONGARCH64)
    void write(u32 offset, u32 value)
    {
        asm volatile("dbar 0" : : : "memory");
        *reinterpret_cast<volatile u32*>(base + offset) = value;
        asm volatile("dbar 0" : : : "memory");
    }
#endif

    u32 read(u32 offset)
    {
#if defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_ARM32)
        asm volatile("dmb sy" : : : "memory");
#elif defined(OK_ARCH_TARGET_RV32) || defined(OK_ARCH_TARGET_RV64)
        asm volatile("fence iorw, iorw" : : : "memory");
#else
        asm volatile("dbar 0" : : : "memory");
#endif
        const auto value = *reinterpret_cast<volatile u32*>(base + offset);
#if defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_ARM32)
        asm volatile("dmb sy" : : : "memory");
#elif defined(OK_ARCH_TARGET_RV32) || defined(OK_ARCH_TARGET_RV64)
        asm volatile("fence iorw, iorw" : : : "memory");
#else
        asm volatile("dbar 0" : : : "memory");
#endif
        return value; // Every selected MMIO profile is little-endian.
    }
};
#endif

#if defined(OK_ARCH_TARGET_PPC)
struct MpcI2c
{
    uptr base;

    u8 read(u32 offset)
    {
        const auto value = *reinterpret_cast<volatile u8*>(base + offset);
        asm volatile("eieio" : : : "memory");
        return value;
    }

    void write(u32 offset, u8 value)
    {
        *reinterpret_cast<volatile u8*>(base + offset) = value;
        asm volatile("eieio" : : : "memory");
    }
};
#endif

#if defined(OK_ARCH_TARGET_I386) || defined(OK_ARCH_TARGET_X86_64) || defined(OK_ARCH_TARGET_MIPS)                     \
    || defined(OK_ARCH_TARGET_MIPS64)
#define OK_ARCH_CMOS_CLOCK 1
// Written once at boot, before any other CPU runs.
constinit CmosClock cmos_clock{};

// Selecting an index writes port 0x70 only; no clock register is written.
struct CmosBus
{
    u32 read(u32 index)
    {
#if defined(OK_ARCH_TARGET_I386) || defined(OK_ARCH_TARGET_X86_64)
        u8 value;
        asm volatile("outb %0, $0x70" : : "a"(static_cast<u8>(index)) : "memory");
        asm volatile("inb $0x71, %0" : "=a"(value) : : "memory");
        return value;
#else
        // The Malta PCI I/O aperture in uncached KSEG1, as in clock.cpp.
        constexpr uptr io = static_cast<uptr>(static_cast<__INTPTR_TYPE__>(-1207959552LL)); // 0xb8000000
        *reinterpret_cast<volatile u8*>(io + 0x70) = static_cast<u8>(index);
        asm volatile("sync" : : : "memory");
        return *reinterpret_cast<volatile u8*>(io + 0x71);
#endif
    }
};
#endif

} // namespace

#if defined(OK_ARCH_TARGET_LOONGARCH64) || defined(OK_ARCH_TARGET_PPC)
void install_fdt_clock(uptr base) noexcept
{
    rtc_base = base;
}
#endif

void install_cmos_clock([[maybe_unused]] CmosClock found) noexcept
{
#ifdef OK_ARCH_CMOS_CLOCK
    cmos_clock = found;
#endif
}

Result<time::EpochReading> read_epoch_source()
{
#if defined(OK_ARCH_TARGET_AARCH64) || defined(OK_ARCH_TARGET_ARM32)
    DeviceBus bus{0x09010000};
    return time::read_pl031(bus);
#elif defined(OK_ARCH_TARGET_RV32) || defined(OK_ARCH_TARGET_RV64)
    DeviceBus bus{0x00101000};
    return time::read_goldfish(bus);
#elif defined(OK_ARCH_TARGET_LOONGARCH64)
    if (!rtc_base)
    {
        return Status::unsupported("no LS7A clock in device tree");
    }
    DeviceBus bus{rtc_base};
    return time::read_ls7a(bus);
#elif defined(OK_ARCH_CMOS_CLOCK)
    if (!cmos_clock.present)
    {
        return Status::unsupported("the platform describes no CMOS clock");
    }
    CmosBus bus{};
    return time::read_mc146818(bus, cmos_clock.century_index);
#elif defined(OK_ARCH_TARGET_PPC)
    if (!rtc_base)
    {
        return Status::unsupported("no ppce500 clock in device tree");
    }
    MpcI2c bus{rtc_base};
    return ppc::read_ds1338(bus);
#else
#error "An epoch capability decision is required for every retained profile"
#endif
}

Status initialize_realtime()
{
    const RealtimeGuard guard(realtime_lock);
    if (clock.boot_info().state != time::AnchorState::uninitialized)
    {
        return clock.boot_status();
    }
    auto before = monotonic_sample();
    if (!before)
    {
        return clock.reject_boot(before.status());
    }
    auto source = read_epoch_source();
    if (!source)
    {
        return clock.reject_boot(source.status());
    }
    auto after = monotonic_sample();
    if (!after)
    {
        return clock.reject_boot(after.status());
    }
    return clock.initialize_boot(source.value(), before.value(), after.value(), clock_resolution_ns());
}

Result<time::RealtimeSample> realtime_sample()
{
    const RealtimeGuard guard(realtime_lock);
    if (clock.info().state != time::AnchorState::ready)
    {
        return clock.status();
    }
    auto current = monotonic_sample();
    if (!current)
    {
        return clock.invalidate(current.status());
    }
    auto sample = clock.read(current.value());
    if (!sample)
    {
        vclock::disable();
    }
    return sample;
}

Result<time::EpochTime> realtime()
{
    auto current = realtime_sample();
    if (!current)
    {
        return current.status();
    }
    return current.value().value;
}

time::AnchorInfo realtime_info()
{
    const RealtimeGuard guard(realtime_lock);
    if (clock.boot_info().state == time::AnchorState::ready)
    {
        if (auto status = clock_status(); !status)
        {
            static_cast<void>(clock.invalidate_boot(status));
            static_cast<void>(clock.invalidate(status));
        }
    }
    return clock.boot_info();
}

time::RealtimeInfo realtime_clock_info()
{
    const RealtimeGuard guard(realtime_lock);
    if (clock.info().state == time::AnchorState::ready)
    {
        if (auto status = clock_status(); !status)
        {
            static_cast<void>(clock.invalidate(status));
        }
    }
    return clock.info();
}

namespace
{
Status notify_setting(Status status)
{
    if (status)
    {
        sched::idle_window.clock_changed();
        smp::return_work[0].post_before_wake();
        if (smp::current_cpu() != 0 && sched::idle_window.interrupt())
        {
            smp::send_ipi(0, smp::ipi_kick);
        }
    }
    return status;
}

// Holding realtime_lock.
Status commit_locked(time::EpochTime value, time::MonotonicPoint point)
{
    if (!clock_status())
    {
        return Status::io_error("realtime setting requires a continuous platform clock");
    }
    const auto status = clock.set(value, point, clock_resolution_ns());
    if (auto* page = vclock::published.load(std::memory_order_acquire); page && status)
    {
        page->set_wall(value, point.nanoseconds);
    }
    return status;
}
} // namespace

Status set_realtime(time::EpochTime value, time::MonotonicPoint point)
{
    Status status;
    {
        const RealtimeGuard guard(realtime_lock);
        status = commit_locked(value, point);
    }
    return notify_setting(status);
}

Status set_realtime_now(time::EpochTime value)
{
    // The sample is taken inside the lock: a reading on another CPU (a kernel
    // section's clock_gettime, an ext4 timestamp) cannot advance the anchor
    // past it before the commit.
    Status status;
    {
        const RealtimeGuard guard(realtime_lock);
        status = time::commit_realtime_setting(value, [] { return monotonic_sample(); }, commit_locked);
    }
    return notify_setting(status);
}

} // namespace ok::arch
