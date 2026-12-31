// Hosted model test: clock_settime's commit against realtime readers on other
// CPUs, through the kernel's own src/arch/realtime.cpp. Threads stand in for
// CPUs (ScopedHostedCpu); the monotonic clock is a shared counter. No RTC,
// interrupt mask or kernel section executes.
#include "../../src/arch/user_clock.hpp"
#include "ok/arch/clock.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/user/clock_set.hpp"

#include <atomic>
#include <barrier>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace ok;

namespace
{
std::atomic<u64> counter{1000};
unsigned checks{};

void expect(bool condition, const char* what)
{
    ++checks;
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(1);
    }
}
} // namespace

namespace ok::arch
{
// Strictly increasing on every CPU, one generation.
Result<time::MonotonicPoint> monotonic_sample()
{
    return time::MonotonicPoint{counter.fetch_add(1) + 1, 1};
}

Status clock_status()
{
    return Status::success();
}

u64 clock_resolution_ns()
{
    return 1;
}
} // namespace ok::arch

int main()
{
    const smp::ScopedHostedCpu boot(0);
    // The x86_64 profile has no qualified RTC: the boot anchor is rejected and
    // only an administrator setting makes realtime ready.
    expect(!arch::initialize_realtime(), "hosted x86_64 accepted a boot RTC");
    expect(!arch::realtime(), "realtime ready before a setting");
    arch::vclock::Data page{};
    page.base(0, 1000000000);
    arch::vclock::published.store(&page);
    smp::return_work[0].begin();
    sched::idle_window.begin();
    {
        const smp::ScopedHostedCpu setter(1);
        expect(arch::set_realtime_now({100, 0}).ok(), "first setting");
    }
    expect(smp::return_work[0].pending(), "retained a stale projection");
    expect(!sched::idle_window.valid(), "idle admitted a stale projection");
    sched::idle_window.end();
    sched::idle_window.reviewing_clock();
    smp::return_work[0].begin();
    sched::idle_window.begin();
    expect(sched::idle_window.valid(), "review did not reopen idle");
    expect(arch::realtime().ok(), "realtime after a setting");
    auto same_wall = [&]
    {
        auto current = arch::realtime_sample();
        u64 output[2]{};
        return current
               && arch::vclock::read<false>(page, 0, output, [&] { return current.value().monotonic.nanoseconds; }) == 0
               && output[0] == static_cast<u64>(current.value().value.seconds)
               && output[1] == current.value().value.nanoseconds;
    };
    expect(same_wall(), "first setting missing from clock page");

    // The hazard set_realtime_now closes: a reading between the setter's
    // sample and its commit advances the anchor past the sample.
    auto early = arch::monotonic_sample();
    expect(early.ok() && arch::realtime().ok(), "sample and reading");
    expect(
        arch::set_realtime({200, 0}, early.value()).code() == StatusCode::io_error,
        "a commit at a sample older than a reading kept continuity"
    );
    expect(arch::realtime().ok(), "a refused commit invalidated realtime");
    expect(same_wall(), "a refused setting changed the clock page");
    expect(sched::idle_window.valid() && !smp::return_work[0].pending(), "refused setting cancelled idle");
    sched::idle_window.end();

    // The kernel's form refuses a value before elapsed monotonic time and
    // checks range and authority before it samples.
    const auto root = user::root_credentials();
    const auto before = counter.load();
    expect(
        user::set_realtime_checked({0, 0}, user::default_user_credentials(), arch::set_realtime_now).code()
                == StatusCode::permission
            && counter.load() == before,
        "an unprivileged setting sampled the clock"
    );
    counter.store(5'000'000'000);
    expect(
        user::set_realtime_checked({4, 999'999'999}, root, arch::set_realtime_now).code()
            == StatusCode::invalid_argument,
        "a setting before elapsed monotonic time was accepted"
    );
    expect(arch::realtime().ok(), "a refused setting invalidated realtime");

    // Readers on two CPUs while CPU 0 sets: every setting and reading holds.
    constexpr int settings = 20000;
    std::atomic<bool> stop{false};
    std::atomic<unsigned> reader_failures{0};
    std::atomic<u64> readings{0};
    auto reader = [&](smp::CpuId cpu)
    {
        const smp::ScopedHostedCpu scoped(cpu);
        while (!stop.load(std::memory_order_relaxed))
        {
            if (!arch::realtime())
            {
                reader_failures.fetch_add(1);
            }
            readings.fetch_add(1, std::memory_order_relaxed);
        }
    };
    std::thread one(reader, 1), two(reader, 2);
    while (readings.load() < 1000)
    {
        std::this_thread::yield();
    }
    // Until enough readings overlapped the settings, too.
    unsigned setter_failures = 0;
    const auto first = readings.load();
    for (i64 index = 0; index < settings || readings.load() - first < 200000; ++index)
    {
        if (!user::set_realtime_checked({1000 + index, 0}, root, arch::set_realtime_now))
        {
            ++setter_failures;
        }
    }
    stop.store(true);
    one.join();
    two.join();
    expect(same_wall(), "clock page did not follow concurrent settings");
    arch::vclock::published.store(nullptr);
    // A split-word snapshot racing publication must never mix two offsets.
    constexpr time::EpochTime low{100, 333}, high{0x100000007LL, 888};
    page.set_wall(low, 0);
    std::atomic<unsigned> snapshots{};
    std::barrier start{2};
    std::thread page_reader(
        [&]
        {
            start.arrive_and_wait();
            // The setter may lose its processor in the middle of an update for a while.
            for (unsigned i = 0; i < 200000 || snapshots.load() < 1000; ++i)
            {
                u64 value[2]{};
                if (arch::vclock::read<false>(page, 0, value, [] { return 0; }) == 0)
                {
                    if (!(value[0] == low.seconds && value[1] == low.nanoseconds)
                        && !(value[0] == high.seconds && value[1] == high.nanoseconds))
                    {
                        reader_failures.fetch_add(1);
                    }
                    snapshots.fetch_add(1);
                }
            }
        }
    );
    start.arrive_and_wait();
    for (unsigned i = 0; i < settings; ++i)
    {
        page.set_wall(i & 1 ? low : high, 0);
    }
    page_reader.join();
    expect(setter_failures == 0, "a setting failed against concurrent readers");
    expect(reader_failures.load() == 0, "a reading failed against concurrent settings");
    expect(
        arch::realtime_clock_info().state == time::AnchorState::ready
            && arch::realtime_clock_info().origin == time::RealtimeOrigin::administrator_software,
        "realtime left ready with the administrator's origin"
    );
    std::printf(
        "PASS %u hosted realtime setting/reader checks (%llu readings); model only\n",
        checks,
        static_cast<unsigned long long>(readings.load())
    );
    return 0;
}
