#include "arch/clock_counter.hpp"
#include "arch/mips_common/compare.hpp"
#include "arch/ppc/decrementer.hpp"
#include "arch/x86_common/entry_pic.hpp"
#include "arch/x86_common/pit.hpp"
#include "hosted_race.hpp"
#include "interrupt/console_ring.hpp"
#include "interrupt/event_counter.hpp"
#include "interrupt/housekeeping.hpp"
#include "interrupt/idle_deadline.hpp"
#include "interrupt/shutdown.hpp"
#include "ok/abi/linux_timer.hpp"
#include "ok/driver/qemu_virt/virtio_pci_input.hpp"
#include "ok/interrupt/irq_chip.hpp"
#include "ok/interrupt/platform.hpp"
#include "ok/net/service_gate.hpp"
#include "ok/sched/idle_window.hpp"
#include "ok/sched/wait_queue.hpp"
#include "ok/smp/bringup.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/kernel_lock.hpp"
#include "ok/smp/return_work.hpp"
#include "ok/time/clocksource.hpp"
#include "ok/time/interval_timer.hpp"
#include "ok/time/latency_histogram.hpp"
#include "ok/user/native_signal_info.hpp"
#include "smp/cpu_time.hpp"
#include "user/runtime/pc_service.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <utility>
#include <vector>

using namespace ok;

#define CHECK(condition)                                                                                               \
    do                                                                                                                 \
    {                                                                                                                  \
        if (!static_cast<bool>(condition))                                                                             \
        {                                                                                                              \
            std::fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition);                                       \
            std::abort();                                                                                              \
        }                                                                                                              \
    } while (false)

static u64 idle_now;
static unsigned idle_reads;
static bool display_due;

bool ok::user::native::runtime_detail::display_service_due()
{
    return display_due;
}

Result<u64> ok::arch::monotonic_nanoseconds()
{
    ++idle_reads;
    return idle_now;
}

static void check_idle_wake()
{
    auto& cpu = smp::cpu_time[0];
    idle_now = 100;
    cpu.begin_idle_wait();
    idle_now = 150;
    ok_interrupt_tick();
    idle_now = 200;
    cpu.end_idle_wait();
    CHECK(cpu.sample([] { return idle_now; }).idle == 50 && idle_reads == 2);
    cpu.begin_idle_wait();
    idle_now = 225;
    ok_interrupt_wake();
    idle_now = 250;
    ok_interrupt_top_half(8);
    CHECK(cpu.sample([] { return idle_now; }).idle == 75 && idle_reads == 4);
    cpu.begin_idle_wait();
    idle_now = 275;
    ok_interrupt_top_half(8);
    idle_now = 300;
    cpu.end_idle_wait();
    CHECK(cpu.sample([] { return idle_now; }).idle == 100 && idle_reads == 6);
    smp::detail::ipi_wake = []() noexcept
    {
        const auto& record = smp::cpu_record(0);
        CHECK(!record.ipis_received.load() && !record.local_ticks.load());
        ok_interrupt_wake();
    };
    cpu.begin_idle_wait();
    idle_now = 325;
    smp::local_tick();
    idle_now = 350;
    cpu.end_idle_wait();
    CHECK(cpu.sample([] { return idle_now; }).idle == 125 && idle_reads == 8);
    CHECK(smp::cpu_record(0).local_ticks.exchange(0) == 1);
    cpu.begin_idle_wait();
    idle_now = 375;
    smp::cpu_record(0).ipi_pending.store(smp::ipi_kick);
    CHECK(smp::receive_ipi() == smp::ipi_kick);
    idle_now = 400;
    cpu.end_idle_wait();
    CHECK(cpu.sample([] { return idle_now; }).idle == 150 && idle_reads == 10);
    smp::detail::ipi_wake = nullptr;
}

static void check_cpu_snapshots()
{
    using Mode = smp::CpuTime::Mode;
    smp::CpuTime cpu{Mode::system};
    constexpr u64 stride = (u64{1} << 32) - 1;
    std::atomic<u64> now{};
    const auto clock = [&] { return now.load(); };
    std::atomic<bool> done{};
    std::thread writer(
        [&]
        {
            for (unsigned i = 0; i < 10000; ++i)
            {
                for (const auto mode : {Mode::idle, Mode::system, Mode::user, Mode::system})
                {
                    now += stride;
                    cpu.transition(mode, clock);
                }
            }
            done = true;
        }
    );
    smp::CpuTime::Totals previous{};
    do
    {
        const auto sample = cpu.sample(clock);
        CHECK(sample.user >= previous.user && sample.system >= previous.system && sample.idle >= previous.idle);
        CHECK(!(sample.user % stride) && !(sample.system % stride) && !(sample.idle % stride));
        CHECK(sample.user + sample.system + sample.idle <= clock());
        previous = sample;
    } while (!done);
    writer.join();
    const auto sample = cpu.sample(clock);
    CHECK(sample.user == 10000 * stride && sample.idle == sample.user && sample.system == 2 * sample.user);
}

struct Serviced
{
    int calls{0};
    interrupt::IrqLine last{0};
    interrupt::ModelIrqChip* chip{nullptr};
    bool masked_during{false};
};

static void service(void* context, interrupt::IrqLine line)
{
    auto& seen = *static_cast<Serviced*>(context);
    ++seen.calls;
    seen.last = line;
    seen.masked_during = seen.chip->masked(line);
}

// A 1 GHz counter whose reads near the ends of a window lose `stall` cycles to
// a busy host, against a timer at 62.5 MHz.
struct Calibration
{
    u64 now{}, armed{}, stall{}, step{100};
    unsigned attempts{};

    arch::x86::Rate run()
    {
        return arch::x86::calibrate_local(
            1'000'000'000,
            [&] { return now += step; },
            [&]
            {
                now += stall;
                armed = now;
                ++attempts;
            },
            [&] { return static_cast<u32>((now - armed) / 16); }
        );
    }
};

static void check_calibration()
{
    Calibration quiet;
    const auto first = quiet.run();
    CHECK(first.hz >= 62'500'000 && first.hz < 62'510'000 && quiet.attempts == 1 && quiet.now < 3'000'000);
    // 200 us are a tenth of 2 ms, but under one percent of 32 ms.
    Calibration busy{.stall = 200'000};
    const auto rate = busy.run();
    CHECK(rate.hz > 62'000'000 && rate.hz < 63'000'000 && busy.attempts == 5 && busy.now < 100'000'000);
    // A host that takes 25 ms at once overshoots a window without spoiling it.
    Calibration late{.step = 25'000'000};
    late.run();
    CHECK(late.now < 200'000'000);
    Calibration hopeless{.stall = 5'000'000};
    CHECK(!hopeless.run().hz && hopeless.now < 110'000'000);
    Calibration stopped{.step = 0};
    CHECK(!stopped.run().hz && stopped.attempts == 1);
    CHECK(arch::x86::local_rate(1'000'000'000, 25'000'000, 1'562'500, 1'000).hz == 62'500'000);
}

static void check_pit()
{
    using namespace arch::x86;
    usize writes{};
    Shot idle{};
    CHECK(idle.delay(0) == Shot::never && Shot::count(idle.delay(0), pit_hz, Pit::maximum) == 0);
    idle.earlier(100'000);
    idle.earlier(200'000);
    const auto count = Shot::count(idle.delay(0), pit_hz, Pit::maximum);
    CHECK(count == 120);
    Pit::once(
        [&](u16 port, u8 value)
        {
            constexpr u8 bytes[]{0x30, 120, 0};
            CHECK(writes < 3 && port == (writes ? 0x40 : 0x43) && value == bytes[writes]);
            ++writes;
        },
        count
    );
    CHECK(writes == 3);
    // Early, duplicate and late deliveries all consult the original target.
    CHECK(Shot::count(idle.delay(50000), 62500000, ~u32{0}) == 3125);
    CHECK(idle.delay(50000) == 50000 && idle.delay(100000) == 0 && idle.delay(8000000000) == 0);
    CHECK(Shot::late(9, ~u64{0} - 100, 100) == 10 && Shot::late(9, 10, 1) == 0);
    CHECK(Shot::count(Shot::never - 1, pit_hz, Pit::maximum) == Pit::maximum);
    CHECK(Shot::count(Shot::never - 1, 62500000, ~u32{0}) == ~u32{0});
    CHECK(Shot::count(1, 62500000, ~u32{0}) == 1);
    CHECK(Shot::count(100000, 62500000, ~u32{0}) == 6250);
    const auto none = Shot::program(Shot::never, 62500000, true);
    const auto boot = Shot::program(idle.delay(0), 62500000, true);
    const auto secondary = Shot::program(idle.delay(0), 62500000, false);
    const auto legacy = Shot::program(idle.delay(0), 0, true);
    CHECK(!none.local && !none.pit && boot.local == 6250 && boot.pit == 12052);
    CHECK(secondary.local == boot.local && !secondary.pit && !legacy.local && legacy.pit == 120);
    // Suppress the local delivery. Only a due wait may complete on the backup.
    CHECK(idle.delay(u64{boot.pit} * 1000000000 / pit_hz) == 0);
    Shot busy{};
    CHECK(busy.delay(0) == Shot::never);
    busy.limit = Shot::slice;
    CHECK(busy.delay(0) == 10000000);
    busy.earlier(100000);
    CHECK(busy.delay(0) == 100000);
    CHECK(local_rate(1000000000, 2000000, 125000, 2).hz == 62500000);
    CHECK(!local_rate(1000000000, 2000000, 0, 2).hz);
    CHECK(!local_rate(1000000000, 2000000, 125000, 40000).hz);

    UserShot user;
    CHECK(!user.matches(busy));
    user.remember(busy);
    CHECK(user.matches(busy));
    CHECK(!user.matches({busy.target - 1, busy.limit}));
    CHECK(!user.matches({busy.target, busy.limit - 1}));
    user.live = false;
    CHECK(!user.matches(busy));
    TimerWatch watch;
    usize kicks = 0;
    const auto kick = [&] { ++kicks; };
    CHECK(watch.start(0) && !watch.start(1));
    CHECK(watch.review(5000, kick) == 2 * Shot::slice && !kicks);
    CHECK(watch.review(2 * Shot::slice, kick) == Shot::never && kicks == 1);
    CHECK(watch.start(3 * Shot::slice));
    watch.stop();
    CHECK(watch.review(5 * Shot::slice, kick) == Shot::never && kicks == 1);

    Cpuid ratio{1, 100, 24000000}, base{2400}, hyper{3000000};
    u32 limit = 0x16, maximum = 0x40000010;
    usize probes{};
    const auto query = [&](u32 leaf) -> Cpuid
    {
        ++probes;
        switch (leaf)
        {
            case 0:
                return {limit};
            case 1:
                return {0, 0, 1u << 31};
            case 0x15:
                return ratio;
            case 0x16:
                return base;
            case 0x40000000:
                return {maximum};
            case 0x40000010:
                return hyper;
            default:
                std::abort();
        }
    };
    CHECK(advertised_rate(query).hz == 2400000000 && probes == 2);
    ratio.a = 0;
    CHECK(advertised_rate(query).hz == 3000000000);
    hyper.a = ~u32{0};
    const auto hint = advertised_rate(query);
    CHECK(hint.hz == 2400000000 && hint.verify);
    limit = 7;
    maximum = 0x40000001;
    CHECK(!advertised_rate(query).hz);
    CHECK(calibration_window * 9 < 238636);
    const auto cycles = 2400000000ULL * calibration_window / pit_hz;
    CHECK(measured_rate(cycles, calibration_window, 1, 10, hint).hz == hint.hz);
    const auto measured = measured_rate(cycles / 2, calibration_window, 1, 10, hint);
    CHECK(measured.hz < hint.hz && measured.error_ppm && measured.error_ppm < 100);
    CHECK(!measured_rate(cycles, calibration_window, cycles, 10, {}).hz);
    CHECK(!measured_rate(~u64{0}, calibration_window, 0, 0, {}).hz);
    Cpuid vendor{0x40000001, 0x54474354, 0x43544743, 0x47435447};
    bool invariant = false;
    auto counter = [&](u32 leaf) -> Cpuid
    {
        switch (leaf)
        {
            case 1:
                return {0, 0, 1u << 31, (1u << 26) | (1u << 4)};
            case 0x80000000:
                return {0x80000007};
            case 0x80000007:
                return {0, 0, 0, invariant ? 256u : 0u};
            default:
                return vendor;
        }
    };
    CHECK(user_tsc(counter, 1, 0) && !user_tsc(counter, 3, 0) && !user_tsc(counter, 1, 4));
    vendor.b = 0;
    CHECK(!user_tsc(counter, 1, 0));
    invariant = true;
    CHECK(user_tsc(counter, 1, 0) && !user_tsc(counter, 3, 0));
}

static void check_entry_pic()
{
    unsigned reads{}, writes{};
    u8 master = 0x35, slave = 0x87;
    const auto read = [&](u16 port)
    {
        CHECK(!writes && port == (reads ? 0xa1 : 0x21));
        ++reads;
        return port == 0x21 ? master : slave;
    };
    const auto write = [&](u16 port, u8 value)
    {
        CHECK(reads == 2 && port == (writes % 2 ? 0xa1 : 0x21));
        ++writes;
        (port == 0x21 ? master : slave) = value;
    };
    const arch::x86::EntryPicMasks routed{true, read, write};
    routed.restore(write);
    CHECK(!reads && !writes);
    const arch::x86::EntryPicMasks early{false, read, write};
    CHECK(reads == 2 && writes == 2 && master == 0xfe && slave == 0xff);
    early.restore(write);
    CHECK(reads == 2 && writes == 4 && master == 0x35 && slave == 0x87);
}

static void check_irq_router()
{
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    Serviced seen{.chip = &chip};
    CHECK(router.bind(3, interrupt::IrqTrigger::level, service, &seen).code() == StatusCode::not_initialized);
    CHECK(!router.bound(3));
    CHECK(chip.initialize().ok());
    CHECK(router.bind(3, interrupt::IrqTrigger::level, nullptr, &seen).code() == StatusCode::invalid_argument);
    CHECK(router.bind(3, interrupt::IrqTrigger::level, service, &seen).ok());
    CHECK(router.bind(3, interrupt::IrqTrigger::level, service, &seen).code() == StatusCode::already_exists);
    CHECK(router.bind(64, interrupt::IrqTrigger::edge, service, &seen).code() == StatusCode::invalid_argument);
    CHECK(!chip.masked(3) && !router.pending());
    // Top half: acknowledged, masked, pending and completed; no handler runs yet.
    router.top_half(3);
    CHECK(chip.acknowledged(3) == 1 && chip.completed(3) == 1 && chip.masked(3));
    CHECK(router.pending() && router.delivered(3) == 1 && seen.calls == 0);
    // A second top half before the drain coalesces into one service.
    router.top_half(3);
    CHECK(router.delivered(3) == 2 && chip.completed(3) == 2);
    // Bottom half: one service with the line still masked, then the line is unmasked.
    CHECK(router.drain() == 1);
    CHECK(seen.calls == 1 && seen.last == 3 && seen.masked_during && !chip.masked(3));
    CHECK(!router.pending() && router.serviced(3) == 1 && router.drain() == 0);
    // An unbound line is counted spurious, masked and completed, never serviced.
    router.top_half(9);
    CHECK(router.spurious() == 1 && chip.masked(9) && chip.completed(9) == 1 && !router.pending());
    router.top_half(300);
    CHECK(router.spurious() == 2);
    // A shared line (PCI INTx): a second handler with the same trigger joins it,
    // another trigger is refused, and one bottom half runs both handlers.
    Serviced other{.chip = &chip};
    CHECK(router.bind(3, interrupt::IrqTrigger::edge, service, &other).code() == StatusCode::invalid_argument);
    CHECK(router.bind(3, interrupt::IrqTrigger::level, service, &other).ok());
    router.top_half(3);
    CHECK(router.drain() == 1 && seen.calls == 2 && other.calls == 1 && !chip.masked(3));
    // Removing one handler keeps the line live; removing the last masks it.
    CHECK(router.unbind(3, service, &seen).ok() && router.bound(3) && !chip.masked(3));
    router.top_half(3);
    CHECK(router.drain() == 1 && seen.calls == 2 && other.calls == 2);
    CHECK(router.unbind(3, service, &seen).code() == StatusCode::not_found);
    CHECK(router.unbind(3, service, &other).ok() && chip.masked(3) && !router.bound(3));
    // A line holds at most max_line_handlers handlers.
    Serviced many[interrupt::IrqRouter<interrupt::ModelIrqChip>::max_line_handlers + 1]{};
    for (auto& entry : many)
    {
        entry.chip = &chip;
    }
    for (usize i = 0; i < interrupt::IrqRouter<interrupt::ModelIrqChip>::max_line_handlers; ++i)
    {
        CHECK(router.bind(5, interrupt::IrqTrigger::level, service, &many[i]).ok());
    }
    CHECK(
        router
            .bind(
                5,
                interrupt::IrqTrigger::level,
                service,
                &many[interrupt::IrqRouter<interrupt::ModelIrqChip>::max_line_handlers]
            )
            .code()
        == StatusCode::overflow
    );
    CHECK(router.controller_errors() == 0);
}

// An event belongs to the handlers bound when it arrived: not to a handler
// that takes over the line, and not to a sharer that joins later.
static void check_irq_retirement()
{
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    CHECK(chip.initialize());
    Serviced first{.chip = &chip}, peer{.chip = &chip}, replacement{.chip = &chip};
    constexpr auto level = interrupt::IrqTrigger::level;
    CHECK(router.bind(4, level, service, &first));
    CHECK(router.bind(4, level, service, &peer));
    CHECK(router.top_half(4));
    // A surviving sharer keeps its event. A replacement cannot inherit it.
    CHECK(router.unbind(4, service, &first));
    CHECK(router.bind(4, level, service, &replacement));
    CHECK(router.drain() == 1 && peer.calls == 1 && !first.calls && !replacement.calls);
    CHECK(!chip.masked(4));

    CHECK(router.top_half(4));
    CHECK(router.unbind(4, service, &peer));
    CHECK(router.unbind(4, service, &replacement));
    CHECK(router.bind(4, level, service, &first));
    CHECK(!router.drain() && !first.calls);
    CHECK(router.top_half(4) && router.drain() == 1 && first.calls == 1);

    // An old completion must not unmask a new binding's pending level.
    struct Rebind
    {
        interrupt::IrqRouter<interrupt::ModelIrqChip>& router;
        Serviced& next;
        interrupt::IrqHandler handler{};
        std::atomic<bool> entered{};
    } state{router, replacement};

    state.handler = [](void* data, interrupt::IrqLine line)
    {
        auto& self = *static_cast<Rebind*>(data);
        self.entered = true;
        while (self.router.bound(line))
        {
            std::this_thread::yield();
        }
        CHECK(self.router.bind(line, level, service, &self.next));
        CHECK(self.router.top_half(line));
    };
    CHECK(router.bind(5, level, state.handler, &state));
    std::thread retire(
        [&]
        {
            smp::ScopedHostedCpu hosted(1);
            while (!state.entered)
            {
                std::this_thread::yield();
            }
            CHECK(router.unbind(5, state.handler, &state));
        }
    );
    CHECK(router.top_half(5) && router.drain() == 2);
    retire.join();
    CHECK(replacement.calls == 1 && replacement.masked_during && !chip.masked(5));
}

// The same between CPUs: one drains all the time while another replaces the
// handler of a line with a pending event. A handler runs only for an
// interrupt that arrived after its own bind.
static void check_irq_retirement_race()
{
    struct Binding
    {
        std::atomic<bool> live{false};
        std::atomic<unsigned> early{0};
    };

    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    CHECK(chip.initialize());
    constexpr auto handler = [](void* data, interrupt::IrqLine)
    {
        auto& self = *static_cast<Binding*>(data);
        if (!self.live.load())
        {
            self.early.fetch_add(1);
        }
    };
    Binding old{}, next{};
    std::atomic<bool> done{false};
    std::array<std::thread, 2> drains;
    for (usize i = 0; i < drains.size(); ++i)
    {
        drains[i] = std::thread(
            [&, i]
            {
                smp::ScopedHostedCpu hosted(static_cast<smp::CpuId>(i + 1));
                while (!done.load())
                {
                    static_cast<void>(router.drain());
                }
            }
        );
    }
    old.live = true;
    for (int round = 0; round < 30000; ++round)
    {
        CHECK(router.bind(4, interrupt::IrqTrigger::level, handler, &old));
        CHECK(router.top_half(4));
        CHECK(router.unbind(4, handler, &old));
        CHECK(router.bind(4, interrupt::IrqTrigger::level, handler, &next));
        CHECK(!chip.masked(4)); // The old drain is over, nothing is pending.
        CHECK(router.unbind(4, handler, &next));
    }
    done = true;
    for (auto& drain : drains)
    {
        drain.join();
    }
    CHECK(next.early.load() == 0 && !router.running() && router.controller_errors() == 0);
}

// Routing on a chip that can target CPUs: the first bind places the line, a
// shared handler keeps it there, retarget moves it, unbind forgets it.
static void check_irq_routing()
{
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    CHECK(chip.initialize().ok());
    Serviced first{.chip = &chip}, second{.chip = &chip};
    CHECK(router.bind(4, interrupt::IrqTrigger::level, service, &first, 3).ok());
    CHECK(router.target(4) == 3 && chip.routed(4) == 3 && !chip.masked(4));
    CHECK(router.bind(4, interrupt::IrqTrigger::level, service, &second, 1).ok());
    CHECK(router.target(4) == 3 && chip.routed(4) == 3);
    // A CPU the chip cannot reach falls back to CPU 0.
    CHECK(router.bind(6, interrupt::IrqTrigger::edge, service, &first, smp::max_cpus).ok());
    CHECK(router.target(6) == 0 && chip.routed(6) == 0);
    CHECK(router.retarget(4, 1).ok() && router.target(4) == 1 && chip.routed(4) == 1 && !chip.masked(4));
    CHECK(router.retarget(4, smp::max_cpus).code() == StatusCode::invalid_argument && router.target(4) == 1);
    CHECK(router.retarget(9, 1).code() == StatusCode::not_found);
    // Pending state survives a move; the drain still services it once.
    router.top_half(4);
    CHECK(router.retarget(4, 2).ok() && router.pending() && chip.masked(4));
    CHECK(router.drain() == 1 && first.calls == 1 && second.calls == 1 && !chip.masked(4));
    CHECK(router.unbind(4, service, &first).ok() && router.unbind(4, service, &second).ok());
    CHECK(!router.bound(4) && router.target(4) == 0);
    // follow() moves a line bind() placed to its waiter, never a line
    // retarget() pinned; a new bind places it afresh.
    CHECK(router.bind(8, interrupt::IrqTrigger::level, service, &first, 2).ok() && router.target(8) == 2);
    CHECK(router.follow(8, 1) && router.target(8) == 1 && chip.routed(8) == 1 && !router.follow(8, 1));
    CHECK(router.retarget(8, 1).ok() && !router.follow(8, 3) && router.target(8) == 1 && chip.routed(8) == 1);
    CHECK(!router.follow(9, 1) && !router.bound(9));
    CHECK(
        router.unbind(8, service, &first).ok() && router.bind(8, interrupt::IrqTrigger::level, service, &first, 2).ok()
    );
    CHECK(router.follow(8, 3) && router.target(8) == 3 && chip.routed(8) == 3);
    CHECK(router.unbind(8, service, &first).ok());
}

// Hotplug: retarget_away moves exactly the bound lines delivered to the
// departing CPU, under the router lock, and keeps their pending state: a
// line whose top half ran on that CPU is still drained once and unmasked.
static void check_irq_retarget_away()
{
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    CHECK(chip.initialize().ok());
    Serviced a{.chip = &chip}, b{.chip = &chip}, c{.chip = &chip}, d{.chip = &chip};
    CHECK(router.bind(3, interrupt::IrqTrigger::level, service, &a, 2).ok());
    CHECK(router.bind(4, interrupt::IrqTrigger::edge, service, &b, 2).ok());
    CHECK(router.bind(5, interrupt::IrqTrigger::level, service, &c, 1).ok());
    // Bound to CPU 2 once, then unbound: no longer a line to move.
    CHECK(router.bind(7, interrupt::IrqTrigger::level, service, &d, 2).ok());
    CHECK(router.unbind(7, service, &d).ok() && router.target(7) == 0);
    // Line 3 is in flight on CPU 2: its top half ran, the drain did not.
    CHECK(router.top_half(3) && chip.masked(3));
    usize asked = 0;
    const usize moved = router.retarget_away(
        2,
        [&](interrupt::IrqLine line)
        {
            ++asked;
            // Line 4 has nowhere else to go.
            return line == 4 ? smp::CpuId{2} : smp::CpuId{1};
        }
    );
    CHECK(moved == 1 && asked == 2);
    CHECK(router.target(3) == 1 && chip.routed(3) == 1 && router.target(4) == 2 && chip.routed(4) == 2);
    CHECK(router.target(5) == 1 && chip.routed(5) == 1 && !router.bound(7) && chip.routed(7) == 2);
    CHECK(router.pending() && router.drain() == 1 && a.calls == 1 && !chip.masked(3));
    CHECK(chip.completed(3) == 1 && router.controller_errors() == 0);
    // No line left on CPU 3; nothing is asked or moved.
    CHECK(
        router.retarget_away(
            3,
            [&](interrupt::IrqLine)
            {
                ++asked;
                return smp::CpuId{0};
            }
        ) == 0
        && asked == 2
    );
}

// A routable model chip that, like the I/O APIC, GICv2 and the PLIC, refuses
// a CPU outside the online mask (CPU 0 is always routable).
class OnlineModelIrqChip final
{
public:
    Status initialize()
    {
        return chip_.initialize();
    }

    Status configure(interrupt::IrqLine line, interrupt::IrqTrigger trigger)
    {
        return chip_.configure(line, trigger);
    }

    Status mask(interrupt::IrqLine line)
    {
        return fail_mask ? Status::io_error("model mask") : chip_.mask(line);
    }

    bool fail_mask{};

    Status unmask(interrupt::IrqLine line)
    {
        return chip_.unmask(line);
    }

    Status acknowledge(interrupt::IrqLine line)
    {
        return chip_.acknowledge(line);
    }

    Status end_of_interrupt(interrupt::IrqLine line)
    {
        return chip_.end_of_interrupt(line);
    }

    [[nodiscard]] usize line_count() const
    {
        return chip_.line_count();
    }

    [[nodiscard]] std::string_view name() const
    {
        return chip_.name();
    }

    Status route(interrupt::IrqLine line, smp::CpuId cpu)
    {
        if (cpu != 0 && (cpu >= smp::max_cpus || (smp::online_mask() & (u32{1} << cpu)) == 0))
        {
            return Status{StatusCode::invalid_argument, "route names an offline CPU"};
        }
        return chip_.route(line, cpu);
    }

    [[nodiscard]] smp::CpuId routed(interrupt::IrqLine line) const
    {
        return chip_.routed(line);
    }

private:
    interrupt::ModelIrqChip chip_;
};

static_assert(interrupt::RoutableIrqChip<OnlineModelIrqChip>);

// Hotplug's leaving order (bringup.cpp leave()): the CPU clears its online
// bit, then retarget_away() moves its lines. A top half's follow() that
// routed a line to it before the move is undone by the move; one delayed past
// it is refused by the chip. Model threads race follow() against the leave.
static void check_irq_follow_against_leave()
{
    OnlineModelIrqChip chip;
    interrupt::IrqRouter<OnlineModelIrqChip> router(chip);
    CHECK(chip.initialize().ok());
    Serviced seen{};
    smp::detail::online.store(0b111);
    CHECK(router.bind(3, interrupt::IrqTrigger::level, service, &seen, 1).ok());
    CHECK(router.bind(4, interrupt::IrqTrigger::level, service, &seen, 0).ok());
    // A follow before the leave lands on CPU 2; the move takes it off.
    CHECK(router.follow(4, 2) && router.target(4) == 2 && chip.routed(4) == 2);
    smp::detail::online.fetch_and(~u32{0b100});
    CHECK(router.retarget_away(2, [](interrupt::IrqLine) { return smp::CpuId{0}; }) == 1);
    CHECK(router.target(4) == 0 && chip.routed(4) == 0);
    // Delayed past the move: refused, nothing reaches the parked CPU.
    CHECK(!router.follow(3, 2) && !router.follow(4, 2));
    CHECK(router.target(3) == 1 && chip.routed(3) == 1 && router.target(4) == 0);
    // Restarted, it is a target again.
    smp::detail::online.fetch_or(0b100);
    CHECK(router.follow(3, 2) && router.target(3) == 2 && chip.routed(3) == 2);
    CHECK(router.follow(3, 1) && router.target(3) == 1);

    constexpr int rounds = 2000;
    for (int round = 0; round < rounds; ++round)
    {
        smp::detail::online.store(0b111);
        std::atomic<bool> go{false};
        std::thread top_half(
            [&]
            {
                const smp::ScopedHostedCpu hosted{1};
                while (!go.load(std::memory_order_acquire))
                    ;
                for (int attempt = 0; attempt < 8; ++attempt)
                {
                    static_cast<void>(router.follow(static_cast<interrupt::IrqLine>(3 + (attempt & 1)), 2));
                }
            }
        );
        go.store(true, std::memory_order_release);
        smp::detail::online.fetch_and(~u32{0b100}, std::memory_order_seq_cst);
        static_cast<void>(router.retarget_away(2, [](interrupt::IrqLine) { return smp::CpuId{0}; }));
        top_half.join();
        CHECK(router.target(3) != 2 && chip.routed(3) != 2 && router.target(4) != 2 && chip.routed(4) != 2);
    }
    CHECK(router.unbind(3, service, &seen).ok() && router.unbind(4, service, &seen).ok());
    smp::detail::online.store(1);
}

// Model threads stand in for CPUs: one takes top halves of three lines while
// three others drain. A line's handlers never run on two threads at once, the
// line stays masked while they run, and every top half is serviced.
struct ConcurrentLine
{
    interrupt::ModelIrqChip* chip{nullptr};
    std::atomic<int> running{0};
    std::atomic<usize> calls{0};
    std::atomic<bool> overlapped{false}, unmasked{false};
};

static void concurrent_service(void* context, interrupt::IrqLine line)
{
    auto& state = *static_cast<ConcurrentLine*>(context);
    if (state.running.fetch_add(1) != 0)
    {
        state.overlapped = true;
    }
    if (!state.chip->masked(line))
    {
        state.unmasked = true;
    }
    // Long enough for another drainer to try the same line.
    std::this_thread::yield();
    state.calls.fetch_add(1);
    state.running.fetch_sub(1);
}

static void check_live_binding_report()
{
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    CHECK(chip.initialize());
    std::atomic<bool> observed{};
    std::thread reader(
        [&]
        {
            const smp::ScopedHostedCpu remote{1};
            for (usize n = 0; n < 100; ++n)
            {
                while (!router.bound(7))
                {
                    std::this_thread::yield();
                }
                observed.store(true, std::memory_order_relaxed);
                while (router.bound(7))
                {
                    std::this_thread::yield();
                }
                observed.store(false, std::memory_order_relaxed);
            }
        }
    );
    for (usize n = 0; n < 100; ++n)
    {
        CHECK(router.bind(7, interrupt::IrqTrigger::level, service, nullptr));
        while (!observed.load(std::memory_order_relaxed))
        {
            std::this_thread::yield();
        }
        CHECK(router.unbind(7, service, nullptr));
        while (observed.load(std::memory_order_relaxed))
        {
            std::this_thread::yield();
        }
    }
    reader.join();
}

static void check_irq_router_concurrency()
{
    interrupt::ModelIrqChip chip;
    interrupt::IrqRouter<interrupt::ModelIrqChip> router(chip);
    CHECK(chip.initialize().ok());
    std::array<ConcurrentLine, 3> lines{};
    for (usize index = 0; index < lines.size(); ++index)
    {
        lines[index].chip = &chip;
        CHECK(router
                  .bind(
                      static_cast<interrupt::IrqLine>(10 + index),
                      interrupt::IrqTrigger::level,
                      concurrent_service,
                      &lines[index],
                      static_cast<smp::CpuId>(index)
                  )
                  .ok());
    }
    constexpr usize rounds = 20000;
    std::atomic<bool> producing{true};
    std::atomic<usize> drained{0};
    std::vector<std::thread> drainers;
    for (smp::CpuId cpu = 1; cpu <= 3; ++cpu)
    {
        drainers.emplace_back(
            [&, cpu]
            {
                smp::ScopedHostedCpu hosted(cpu);
                while (producing.load() || router.pending())
                {
                    drained.fetch_add(router.drain());
                }
            }
        );
    }
    {
        smp::ScopedHostedCpu hosted(0);
        // The device raises a line only while it is unmasked, as a controller
        // delivers it only then.
        for (usize round = 0; round < rounds; ++round)
        {
            const auto line = static_cast<interrupt::IrqLine>(10 + round % lines.size());
            if (!chip.masked(line))
            {
                CHECK(router.top_half(line));
            }
        }
        producing = false;
    }
    for (auto& thread : drainers)
    {
        thread.join();
    }
    drained.fetch_add(router.drain());
    usize delivered = 0, serviced = 0;
    for (usize index = 0; index < lines.size(); ++index)
    {
        const auto line = static_cast<interrupt::IrqLine>(10 + index);
        CHECK(!lines[index].overlapped && !lines[index].unmasked && !chip.masked(line));
        CHECK(router.serviced(line) == lines[index].calls && router.delivered(line) == lines[index].calls);
        delivered += router.delivered(line);
        serviced += lines[index].calls;
    }
    CHECK(delivered == serviced && drained == serviced && serviced != 0 && !router.pending());
    CHECK(router.controller_errors() == 0 && router.spurious() == 0);
}

// A model of the x86 I/O APIC: edge lines stay unmasked across their bottom
// half (loses_masked_edges), so an edge during the handlers marks the line
// pending again while it runs.
class EdgeModelIrqChip final
{
public:
    Status initialize()
    {
        return chip_.initialize();
    }

    Status configure(interrupt::IrqLine line, interrupt::IrqTrigger trigger)
    {
        return chip_.configure(line, trigger);
    }

    Status mask(interrupt::IrqLine line)
    {
        return fail_mask ? Status::io_error("model mask") : chip_.mask(line);
    }

    bool fail_mask{};

    Status unmask(interrupt::IrqLine line)
    {
        return chip_.unmask(line);
    }

    Status acknowledge(interrupt::IrqLine line)
    {
        return chip_.acknowledge(line);
    }

    Status end_of_interrupt(interrupt::IrqLine line)
    {
        return chip_.end_of_interrupt(line);
    }

    [[nodiscard]] usize line_count() const
    {
        return chip_.line_count();
    }

    [[nodiscard]] std::string_view name() const
    {
        return chip_.name();
    }

    [[nodiscard]] bool loses_masked_edges() const
    {
        return true;
    }

    [[nodiscard]] bool masked(interrupt::IrqLine line) const
    {
        return chip_.masked(line);
    }

private:
    interrupt::ModelIrqChip chip_;
};

static_assert(interrupt::IrqChip<EdgeModelIrqChip>);

// A handler a test holds inside its bottom half until released, and whose
// context the test "frees" (poisons) once unbind() returned.
struct HeldHandler
{
    std::atomic<bool> entered{false}, release{false}, poisoned{false}, used_after_free{false};
    std::atomic<int> calls{0};
    interrupt::IrqRouter<EdgeModelIrqChip>* router{nullptr};
    interrupt::IrqLine refire{0xff};
};

static void held_service(void* context, interrupt::IrqLine line)
{
    auto& held = *static_cast<HeldHandler*>(context);
    held.entered.store(true);
    // An edge of the same line while its handlers run (an unmasked line).
    if (held.refire == line && held.calls.load() == 0)
    {
        CHECK(held.router->top_half(line));
    }
    while (!held.release.load())
    {
        std::this_thread::yield();
    }
    if (held.poisoned.load())
    {
        held.used_after_free = true;
    }
    held.calls.fetch_add(1);
}

// unbind() against a handler running on another CPU: it returns only after
// the handler returned, so the module may free the context then (spec 2, IRQ
// rules). A drain on a third CPU that finds the line running leaves it
// pending, and the running CPU serves the edge at its recheck.
static void check_irq_unbind_waits_for_running()
{
    EdgeModelIrqChip chip;
    interrupt::IrqRouter<EdgeModelIrqChip> router(chip);
    CHECK(chip.initialize().ok());
    constexpr int rounds = 200;
    usize waited = 0;
    for (int round = 0; round < rounds; ++round)
    {
        HeldHandler held{};
        held.router = &router;
        CHECK(router.bind(5, interrupt::IrqTrigger::edge, held_service, &held).ok());
        {
            smp::ScopedHostedCpu hosted(0);
            CHECK(router.top_half(5));
        }
        std::thread drainer(
            [&]
            {
                smp::ScopedHostedCpu hosted(1);
                CHECK(router.drain() == 1);
            }
        );
        while (!held.entered.load())
        {
            std::this_thread::yield();
        }
        CHECK(router.running(5) && router.running());
        std::atomic<bool> unbound{false};
        std::thread unbinder(
            [&]
            {
                smp::ScopedHostedCpu hosted(2);
                CHECK(router.unbind(5, held_service, &held).ok());
                unbound.store(true);
            }
        );
        // The handler is removed at once (a new top half is unclaimed), but
        // unbind() keeps waiting while the old snapshot runs.
        while (router.bound(5))
        {
            std::this_thread::yield();
        }
        for (int spin = 0; spin < 20; ++spin)
        {
            std::this_thread::yield();
        }
        CHECK(!unbound.load() && held.calls.load() == 0);
        ++waited;
        held.release.store(true);
        unbinder.join();
        // unbind() returned: no CPU runs the handler any more; free the context.
        held.poisoned.store(true);
        drainer.join();
        CHECK(!held.used_after_free.load() && held.calls.load() == 1 && !router.running(5) && !router.running());
    }
    CHECK(waited != 0);

    // The recheck: an edge during the handlers is served by the same drain,
    // and a concurrent drain that finds the line running skips it.
    HeldHandler edge{};
    edge.router = &router;
    edge.refire = 6;
    CHECK(router.bind(6, interrupt::IrqTrigger::edge, held_service, &edge).ok());
    {
        smp::ScopedHostedCpu hosted(0);
        CHECK(router.top_half(6));
    }
    std::atomic<usize> first{0};
    std::thread runner(
        [&]
        {
            smp::ScopedHostedCpu hosted(1);
            first.store(router.drain());
        }
    );
    while (!edge.entered.load())
    {
        std::this_thread::yield();
    }
    // The refired edge is pending while the line runs on CPU 1.
    while (!router.pending())
    {
        std::this_thread::yield();
    }
    smp::return_work[0].begin();
    {
        smp::ScopedHostedCpu hosted(2);
        CHECK(router.drain() == 0 && router.pending());
    }
    CHECK(smp::return_work[0].pending());
    edge.release.store(true);
    runner.join();
    CHECK(first.load() == 2 && edge.calls.load() == 2 && router.serviced(6) == 2 && !router.running(6));
    CHECK(!chip.masked(6));
    {
        smp::ScopedHostedCpu hosted(2);
        // The flag CPU 2 left pending was the one CPU 1 served at its recheck.
        static_cast<void>(router.drain());
        CHECK(!router.pending() && router.serviced(6) == 2);
    }
    CHECK(router.unbind(6, held_service, &edge).ok());
    CHECK(router.controller_errors() == 0);
}

// Both contexts must survive the local snapshot, including its later callback.
static void check_irq_self_unbind()
{
    EdgeModelIrqChip chip;
    interrupt::IrqRouter<EdgeModelIrqChip> router(chip);
    CHECK(chip.initialize());

    struct Shared
    {
        interrupt::IrqRouter<EdgeModelIrqChip>& router;
        interrupt::IrqHandler first{};
        interrupt::IrqHandler peer{};
        int calls{};
    } state{router};

    state.first = [](void* context, interrupt::IrqLine line)
    {
        auto& s = *static_cast<Shared*>(context);
        CHECK(s.router.unbind(line, s.peer, context).code() == StatusCode::busy);
        CHECK(s.router.unbind(line, s.first, context).code() == StatusCode::busy);
    };
    state.peer = [](void* context, interrupt::IrqLine) { ++static_cast<Shared*>(context)->calls; };
    CHECK(router.bind(7, interrupt::IrqTrigger::level, state.first, &state));
    CHECK(router.bind(7, interrupt::IrqTrigger::level, state.peer, &state));
    smp::ScopedHostedCpu hosted(1);
    CHECK(router.top_half(7) && router.drain() == 1 && state.calls == 1 && !router.running());
    CHECK(router.unbind(7, state.first, &state));
    chip.fail_mask = true;
    CHECK(router.unbind(7, state.peer, &state).code() == StatusCode::io_error && router.bound(7));
    chip.fail_mask = false;
    CHECK(router.top_half(7) && router.drain() == 1 && state.calls == 2);
    CHECK(router.unbind(7, state.peer, &state) && !router.bound(7));
}

// A device that edges on every handler run (an unmasked edge line under a
// flood): one drain runs the line's handlers twice (the run and its recheck)
// and leaves it pending for the next drain instead of staying on it.
struct Flooding
{
    interrupt::IrqRouter<EdgeModelIrqChip>* router{};
    int calls{};
};

static void flooding_service(void* context, interrupt::IrqLine line)
{
    auto& state = *static_cast<Flooding*>(context);
    ++state.calls;
    CHECK(state.router->top_half(line));
}

static void check_irq_flood_bounded()
{
    EdgeModelIrqChip chip;
    interrupt::IrqRouter<EdgeModelIrqChip> router(chip);
    CHECK(chip.initialize().ok());
    Flooding state{&router};
    CHECK(router.bind(8, interrupt::IrqTrigger::edge, flooding_service, &state).ok());
    smp::ScopedHostedCpu hosted(1);
    CHECK(router.top_half(8));
    smp::return_work[0].begin();
    CHECK(router.drain() == 2 && state.calls == 2 && router.pending() && !router.running(8));
    CHECK(smp::return_work[0].pending());
    CHECK(router.drain() == 2 && state.calls == 4 && router.pending());
    CHECK(router.serviced(8) == 4 && !chip.masked(8));
    CHECK(router.unbind(8, flooding_service, &state).ok());
    // The flag the last run left is served without a handler.
    CHECK(router.drain() <= 1 && !router.pending() && state.calls == 4);
    CHECK(router.controller_errors() == 0);
}

static void check_wait_queue()
{
    sched::WaitQueue<2> queue;
    sched::WaitRegistration a, b, c;
    auto ta = queue.prepare(a, 1, 10);
    auto tb = queue.prepare(b, 1, 11);
    CHECK(ta && tb && queue.waiting() == 2);
    CHECK(queue.prepare(c, 1, 12).status().code() == StatusCode::overflow);
    CHECK(!c.active());
    // Condition became ready before sleeping: cancel instead of sleeping.
    CHECK(queue.cancel(tb.value()) && b.completion() == sched::WaitCompletion::cancelled);
    CHECK(!queue.cancel(tb.value()));
    CHECK(queue.wake_one(sched::WakeSource::interrupt));
    CHECK(a.completion() == sched::WaitCompletion::ready && !a.active());
    CHECK(queue.waiting() == 0 && !queue.wake_one(sched::WakeSource::thread));
    CHECK(queue.wakes(sched::WakeSource::interrupt) == 1);
    CHECK(queue.prepare(a, 1, 10) && queue.prepare(b, 1, 11));
    CHECK(queue.wake_all(sched::WakeSource::timer, sched::WaitCompletion::timeout) == 2);
    CHECK(a.completion() == sched::WaitCompletion::timeout && b.completion() == sched::WaitCompletion::timeout);
}

// Registrations armed elsewhere (the scheduler) are enlisted, possibly in
// several queues; a wait completed through one queue leaves stale entries
// that never touch the registration's next wait.
static void check_wait_queue_enlist()
{
    sched::WaitQueue<2> first, second;
    sched::WaitRegistration a, b;
    CHECK(first.enlist(a).code() == StatusCode::invalid_argument);
    auto ta = a.arm(1, 10);
    auto tb = b.arm(1, 11);
    CHECK(ta && tb && first.enlist(a) && second.enlist(a) && first.enlist(b));
    CHECK(first.enlist(a).code() == StatusCode::already_exists && first.waiting() == 2);
    CHECK(second.wake_one(sched::WakeSource::interrupt) && a.completion() == sched::WaitCompletion::ready);
    // The stale entry for a is skipped; b is the next live waiter.
    auto again = a.arm(1, 10);
    CHECK(again);
    CHECK(first.wake_one(sched::WakeSource::interrupt) && b.completion() == sched::WaitCompletion::ready);
    CHECK(a.pending(again.value()) && first.waiting() == 0);
    // notify keeps waiters its visitor declines and drops the ones it took.
    CHECK(first.enlist(a));
    usize seen = 0;
    CHECK(
        first.notify(
            [&](sched::WaitTicket t)
            {
                ++seen;
                return t != again.value();
            }
        ) == 0
        && seen == 1
    );
    CHECK(first.waiting() == 1 && a.pending(again.value()));
    CHECK(a.complete(again.value(), sched::WaitCompletion::ready));
    seen = 0;
    CHECK(
        first.notify(
            [&](sched::WaitTicket)
            {
                ++seen;
                return true;
            }
        ) == 0
        && seen == 0 && first.waiting() == 0
    );
    // A full queue counts stale entries as free.
    auto t1 = a.arm(1, 10);
    auto t2 = b.arm(1, 11);
    CHECK(t1 && t2 && second.enlist(a) && second.enlist(b));
    CHECK(a.cancel() && second.prune() == 1 && second.waiting() == 1);
}

static void check_wake_source()
{
    sched::WaitRegistration registration;
    auto ticket = registration.arm(1, 10);
    CHECK(ticket && registration.source() == sched::WakeSource::thread);
    CHECK(registration.complete(ticket.value(), sched::WaitCompletion::ready, sched::WakeSource::interrupt));
    CHECK(registration.source() == sched::WakeSource::interrupt);
    // A timeout is a timer wake whatever the caller names; arm() resets it.
    ticket = registration.arm(1, 10);
    CHECK(ticket && registration.source() == sched::WakeSource::thread);
    CHECK(registration.complete(ticket.value(), sched::WaitCompletion::timeout, sched::WakeSource::poll));
    CHECK(registration.source() == sched::WakeSource::timer);
    // A refused completion records nothing.
    CHECK(!registration.complete(ticket.value(), sched::WaitCompletion::ready, sched::WakeSource::interrupt));
    CHECK(registration.source() == sched::WakeSource::timer);
}

// Exercise event sources before starting the model controller.
static void check_event_sources()
{
    using interrupt::EventSource;
    // Undriven: served on every pass; a repost is not counted but keeps the
    // loop from idling until the next pass takes it.
    smp::return_work[0].begin();
    interrupt::post_event(EventSource::network);
    CHECK(smp::return_work[0].pending());
    smp::return_work[0].begin();
    ok_interrupt_tick();
    CHECK(smp::return_work[0].pending());
    CHECK(interrupt::events_posted());
    CHECK(interrupt::take_event(EventSource::network) && !interrupt::events_posted());
    CHECK(interrupt::take_event(EventSource::network));
    CHECK(interrupt::event_wake_source(EventSource::network) == sched::WakeSource::poll);
    auto stats = interrupt::event_statistics(EventSource::network);
    CHECK(!stats.driven && stats.posted == 0 && stats.served == 0 && stats.polled == 2);
    // Driven: served once per post.
    interrupt::drive_events(EventSource::network);
    CHECK(interrupt::event_driven(EventSource::network) && !interrupt::take_event(EventSource::network));
    interrupt::post_event(EventSource::network);
    interrupt::post_event(EventSource::network);
    CHECK(interrupt::events_posted());
    CHECK(interrupt::take_event(EventSource::network) && !interrupt::events_posted());
    CHECK(!interrupt::take_event(EventSource::network));
    CHECK(interrupt::event_wake_source(EventSource::network) == sched::WakeSource::interrupt);
    // A consumer that cannot serve the source drops its post uncounted.
    interrupt::post_event(EventSource::network);
    interrupt::discard_event(EventSource::network);
    CHECK(!interrupt::events_posted() && !interrupt::take_event(EventSource::network));
    stats = interrupt::event_statistics(EventSource::network);
    CHECK(stats.driven && stats.posted == 3 && stats.served == 1 && stats.polled == 2);
    // Sources are independent.
    CHECK(!interrupt::event_driven(EventSource::input) && interrupt::take_event(EventSource::input));
}

// A secondary CPU's bottom half posts while the consumer posts again for a
// receive budget that stopped short: no post is missing from the count.
static void check_network_event_race()
{
    using namespace interrupt;
    constexpr auto network = EventSource::network;
    const auto before = event_statistics(network);
    CHECK(before.driven && !events_posted());
    constexpr usize posts = 100000;
    std::atomic<unsigned> ready{};
    auto producer = [&](smp::CpuId cpu)
    {
        smp::ScopedHostedCpu here(cpu);
        ++ready;
        while (ready.load() != 2)
        {
            std::this_thread::yield();
        }
        for (usize i = 0; i < posts; ++i)
        {
            post_event(network);
        }
    };
    std::thread ap(producer, 1);
    producer(0);
    ap.join();
    CHECK(event_statistics(network).posted == before.posted + 2 * posts);
    CHECK(take_event(network) && !take_event(network));
    CHECK(event_statistics(network).served == before.served + 1);
    smp::cpu_record(0).ipi_pending.store(0);
}

// A post from a CPU other than the consumer sends the consumer one IPI per
// idle-to-posted change; the consumer's own posts send none.
static std::array<usize, smp::max_cpus> model_ipis{};

static void check_event_consumer_ipi()
{
    using interrupt::EventSource;
    smp::detail::online.store(0b11);
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept { ++model_ipis[cpu]; };
    interrupt::drive_events(EventSource::console);
    {
        smp::ScopedHostedCpu secondary(1);
        interrupt::post_event(EventSource::console);
        interrupt::post_event(EventSource::console);
        CHECK(model_ipis[0] == 1 && model_ipis[1] == 0);
        CHECK((smp::cpu_record(0).ipi_pending.exchange(0) & smp::ipi_device) != 0);
    }
    CHECK(interrupt::take_event(EventSource::console) && !interrupt::take_event(EventSource::console));
    interrupt::post_event(EventSource::console);
    CHECK(model_ipis[0] == 1);
    CHECK(interrupt::take_event(EventSource::console));
    {
        smp::ScopedHostedCpu secondary(1);
        interrupt::post_event(EventSource::console);
        CHECK(model_ipis[0] == 2);
    }
    CHECK(interrupt::take_event(EventSource::console));
    CHECK(interrupt::take_event(EventSource::audio));
    interrupt::drive_events(EventSource::audio);
    CHECK(!interrupt::take_event(EventSource::audio));
    auto& work = smp::return_work[interrupt::event_consumer];
    work.begin();
    CHECK(work.try_idle());
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept
    {
        CHECK(smp::return_work[cpu].pending());
        ++model_ipis[cpu];
    };
    {
        smp::ScopedHostedCpu secondary(1);
        interrupt::post_event(EventSource::audio);
    }
    // A new turn can begin before the pending bit has been consumed.
    CHECK(!work.try_idle());
    work.begin();
    {
        smp::ScopedHostedCpu secondary(1);
        interrupt::post_event(EventSource::audio);
        CHECK(work.pending());
    }
    CHECK(model_ipis[0] == 3 && !interrupt::take_event(EventSource::network));
    CHECK(interrupt::events_posted() && interrupt::take_event(EventSource::audio));
    CHECK(!interrupt::events_posted() && !interrupt::take_event(EventSource::audio));
    smp::detail::ipi_sender = nullptr;
    smp::detail::online.store(1);
    smp::cpu_record(0).ipi_pending.store(0);
}

// A driver completion and a consumer repost can race without the kernel lock.
static void check_audio_reposts()
{
    using interrupt::EventSource;
    constexpr usize count = 100000;
    const auto before = interrupt::event_statistics(EventSource::audio);
    const auto polls = interrupt::event_statistics(EventSource::input).polled;
    interrupt::post_event(EventSource::audio);
    std::atomic<bool> go{};
    const auto post = [&]
    {
        for (usize i = 0; i < count; ++i)
        {
            interrupt::post_event(EventSource::audio);
            // Stress both CPUs' pass counters independently of the driven source.
            CHECK(interrupt::take_event(EventSource::input));
        }
    };
    std::thread producer(
        [&]
        {
            smp::ScopedHostedCpu secondary(1);
            go.store(true, std::memory_order_release);
            post();
        }
    );
    while (!go.load(std::memory_order_acquire))
    {
        std::this_thread::yield();
    }
    post();
    producer.join();
    CHECK(interrupt::take_event(EventSource::audio) && !interrupt::take_event(EventSource::audio));
    const auto after = interrupt::event_statistics(EventSource::audio);
    CHECK(after.posted - before.posted == 2 * count + 1 && after.served == before.served + 1);
    CHECK(interrupt::event_statistics(EventSource::input).polled - polls == 2 * count);
}

struct ModelUart
{
    int fifo[600]{};
    usize head{0}, tail{0}, reads{0};

    void receive(int value)
    {
        fifo[head++] = value;
    }

    int read()
    {
        ++reads;
        return tail == head ? -1 : fifo[tail++];
    }
};

static void check_console_ring()
{
    usize samples{};
    CHECK(!interrupt::console_tx_ready(
        [&]
        {
            ++samples;
            return false;
        },
        [] { return true; }
    ));
    CHECK(samples == 100000);
    CHECK(interrupt::console_tx_ready([&] { return ++samples > 200000; }, [] { return false; }));
    using interrupt::EventSource;
    ModelUart uart;
    const auto read = [&] { return uart.read(); };
    interrupt::ConsoleRing<4> ring;
    // Before the console is driven the ring reads the UART itself.
    CHECK(!interrupt::event_driven(EventSource::console));
    uart.receive('a');
    CHECK(ring.take(read) == 'a' && ring.take(read) == -1);
    interrupt::drive_events(EventSource::console);
    // Driven: no UART access outside the handler.
    uart.receive('b');
    const usize reads = uart.reads;
    CHECK(!interrupt::take_event(EventSource::console) && ring.take(read) == -1 && uart.reads == reads);
    ring.fill(read);
    CHECK(interrupt::take_event(EventSource::console) && ring.take(read) == 'b');
    CHECK(!interrupt::take_event(EventSource::console) && ring.take(read) == -1);
    // A burst larger than the ring: the handler leaves the rest in the FIFO
    // and take() refills from it once the ring drains, posting until empty.
    for (int value = 0; value < 10; ++value)
    {
        uart.receive('0' + value);
    }
    ring.fill(read);
    for (int value = 0; value < 10; ++value)
    {
        CHECK(interrupt::take_event(EventSource::console) && ring.take(read) == '0' + value);
    }
    CHECK(!interrupt::take_event(EventSource::console));
    // A level UART: a full ring with bytes left in the FIFO turns its receive
    // interrupt off once, and take() turns it on again after emptying the FIFO.
    int quiet_calls = 0;
    bool quiet = false;
    const auto set_quiet = [&](bool value)
    {
        ++quiet_calls;
        quiet = value;
    };
    for (int value = 0; value < 6; ++value)
    {
        uart.receive('A' + value);
    }
    ring.fill(read, set_quiet);
    CHECK(quiet && quiet_calls == 1);
    ring.fill(read, set_quiet);
    CHECK(quiet && quiet_calls == 1);
    for (int value = 0; value < 4; ++value)
    {
        CHECK(interrupt::take_event(EventSource::console) && ring.take(read, set_quiet) == 'A' + value && quiet);
    }
    CHECK(
        interrupt::take_event(EventSource::console) && ring.take(read, set_quiet) == 'E' && !quiet && quiet_calls == 2
    );
    CHECK(interrupt::take_event(EventSource::console) && ring.take(read, set_quiet) == 'F');
    CHECK(!interrupt::take_event(EventSource::console) && quiet_calls == 2);

    // A shared-line handler can be the one to finish a quiet refill.
    for (int i = 0; i < 5; ++i)
    {
        uart.receive(i);
    }
    ring.fill(read, set_quiet);
    CHECK(quiet);
    for (int i = 0; i < 4; ++i)
    {
        CHECK(ring.take(read, set_quiet) == i);
    }
    ring.fill(read, set_quiet);
    CHECK(!quiet && ring.take(read, set_quiet) == 4);
    interrupt::discard_event(EventSource::console);

    constexpr unsigned count = 12000;
    unsigned next{};
    std::atomic<bool> done{};
    const auto fifo = [&] { return next == count ? -1 : static_cast<int>((next++) % 251); };
    std::thread handler(
        [&]
        {
            const smp::ScopedHostedCpu remote{1};
            while (!done.load())
            {
                ring.fill(fifo);
            }
        }
    );
    for (unsigned i = 0; i < count;)
    {
        const int value = ring.take(fifo);
        if (value >= 0)
        {
            CHECK(value == static_cast<int>(i % 251));
            ++i;
        }
    }
    done = true;
    handler.join();
    CHECK(ring.take(fifo) == -1 && next == count);
    interrupt::discard_event(EventSource::console);
}

// An ideal counter with no intervening service time or external interrupts.
static void check_idle_timer(const char* profile, interrupt::IdleTimer timer, u32 expected)
{
    using interrupt::IdleDeadline;
    constexpr u64 second = time::nanoseconds_per_second;
    const auto ns = [&](u64 ticks) { return (ticks * second + timer.hz - 1) / timer.hz; };
    const auto baseline = 120 * timer.hz / timer.watchdog;
    arch::detail::CounterClock clock;
    CHECK(clock.initialize(timer.hz, 0, timer.narrow ? 32 : 64));
    u64 empty = 0;
    for (u64 at = 0; at < 120 * timer.hz;)
    {
        IdleDeadline idle{};
        const auto arm = interrupt::idle_arm(
            &idle,
            timer,
            [&](u64& raw)
            {
                raw = timer.narrow ? static_cast<u32>(at) : at;
                return clock.at_counter(raw);
            },
            [&] { return at; }
        );
        if (!timer.narrow)
        {
            CHECK(arm.disarmed && !arm.ticks && idle.target == IdleDeadline::never);
            break;
        }
        CHECK(arm.ticks == 0x7fffffff && !arm.disarmed);
        at += arm.ticks;
        empty += at <= 120 * timer.hz;
        CHECK(clock.sample(static_cast<u32>(at)).value() == at / timer.hz * second + at % timer.hz * second / timer.hz);
    }
    CHECK(empty == (timer.narrow ? 120 * timer.hz / timer.maximum : 0));
    CHECK(IdleDeadline{second}.ticks(0, timer) == timer.hz);
    CHECK(
        interrupt::idle_arm(
            nullptr,
            timer,
            [](u64&) { return Result<u64>{0}; },
            [] { return u64{0}; }
        ).ticks
        == timer.watchdog
    );
    CHECK(IdleDeadline{1000000}.ticks(0, timer) == expected);
    // A 3 ms deschedule during conversion cannot move a 4 ms comparator.
    u64 counter = 0xfffffff0;
    const auto read = [&] { return counter; };
    const auto sample = [&](u64& origin)
    {
        origin = counter;
        counter += 3 * timer.hz / 1000;
        return Result<u64>{0};
    };
    IdleDeadline delayed{4000000};
    const auto arm = interrupt::idle_arm(&delayed, timer, sample, read);
    const auto end = 0xfffffff0ULL + time::duration_ticks(4000000, timer.hz).value();
    CHECK(arm.compare() == end);
    CHECK(static_cast<u32>(arm.origin) + static_cast<u32>(arm.ticks) == static_cast<u32>(end));
    u32 loaded{};
    CHECK(arm.countdown(timer, read, [&](u32 count) { loaded = count; }));
    CHECK(counter + loaded >= end && counter + loaded - end < timer.quantum);
    // Lose the CPU between calculating the count and writing it.
    unsigned writes{};
    CHECK(arm.countdown(
        timer,
        read,
        [&](u32 count)
        {
            if (!writes++)
            {
                counter += timer.hz / 2000;
            }
            loaded = count;
        }
    ));
    CHECK(counter + loaded >= end && counter + loaded - end < timer.quantum);
    CHECK(writes == 2);
    writes = 0;
    CHECK(!arm.countdown(
        timer,
        read,
        [&](u32)
        {
            ++writes;
            counter += timer.hz / 50000;
        }
    ));
    CHECK(writes == 3 && counter < end);
    CHECK(!arm.countdown(timer, read, [&](u32) { counter = end; }));
    CHECK(!arm.countdown(timer, read, [](u32) { CHECK(false); }));
    usize before = 0, after = 0;
    for (const u64 us : {100, 500, 1000, 2000, 5000, 9000, 10000, 11000, 100000})
    {
        const u64 target = us * 1000;
        const u64 needed = time::duration_ticks(target, timer.hz).value();
        before += (needed + timer.watchdog - 1) / timer.watchdog;
        u64 elapsed = 0;
        while (elapsed < needed)
        {
            IdleDeadline idle{target};
            const u64 count = idle.ticks(elapsed * second / timer.hz, timer);
            CHECK(count && count <= timer.maximum && count % timer.quantum == 0);
            elapsed += count;
            ++after;
        }
        CHECK(elapsed - needed < timer.quantum + 1);
        CHECK(IdleDeadline{target}.ticks(ns(elapsed), timer) == 0);
    }
    CHECK(after == 9 && after < before);
    std::printf(
        "%s model: empty 120s %llu -> %llu, sleep wakes %zu -> %zu, 1ms ticks %u -> %u\n",
        profile,
        static_cast<unsigned long long>(baseline),
        static_cast<unsigned long long>(empty),
        before,
        after,
        timer.watchdog,
        expected
    );
}

static void check_one_shots()
{
    using interrupt::IdleTimer;
    for (auto timer : {IdleTimer::booke(), IdleTimer::stable(100000000)})
    {
        interrupt::IdleDeadline maintenance{};
        const auto arm = interrupt::idle_arm(
            &maintenance,
            timer,
            [](u64& raw)
            {
                raw = 0;
                return Result<u64>{0};
            },
            [] { return u64{0}; }
        );
        CHECK(arm.disarmed && !arm.ticks);
        CHECK(!arm.countdown(timer, [] { return u64{}; }, [](u32) { CHECK(false); }));
    }
    check_idle_timer("rv64", IdleTimer::clint(), 10000);
    check_idle_timer("aarch64", IdleTimer::generic(62500000), 62500);
    check_idle_timer("rv32", IdleTimer::clint(), 10000);
    check_idle_timer("arm32", IdleTimer::generic(62500000), 62500);
    check_idle_timer("loongarch64", IdleTimer::stable(100000000), 100000);
    check_idle_timer("mips", IdleTimer::malta(160000000), 160000);
    check_idle_timer("mips64", IdleTimer::malta(160000000), 160000);
    check_idle_timer("ppc", IdleTimer::booke(), 400000);
    CHECK((interrupt::IdleArm{~u64{0} - 2, 3}.compare() == 0));
    CHECK(arch::mips::compare_ahead(0xfffffff0, 3, 20));
    CHECK(!arch::mips::compare_ahead(0xfffffff0, 4, 20));
    CHECK(!arch::ppc::decrementer_live(30, 32, 1));
    CHECK(arch::ppc::decrementer_live(~u64{0}, 0, 2));
    CHECK(interrupt::IdleDeadline{1000000}.ticks(0, IdleTimer::malta(159997001)) == 159998);
    // TCFG rounds the load, but admission ends at the requested tick.
    const auto stable = IdleTimer::stable(100000001);
    const interrupt::IdleArm arm{0, interrupt::IdleDeadline{1000000}.ticks(0, stable)};
    u64 now{};
    const auto load = [&](u32 count)
    {
        CHECK(count == 100004);
        now = 100001;
    };
    CHECK(!arm.countdown(stable, [&] { return now; }, load));
}

static void check_calibrated_clock()
{
    time::ModelClockSource source(24'000'000); // 24 MHz, like the QEMU virt generic timer
    time::CalibratedClock<time::ModelClockSource> clock(source);
    CHECK(clock.monotonic_ns().status().code() == StatusCode::not_initialized);
    source.advance(1234);
    CHECK(clock.initialize().ok());
    CHECK(clock.monotonic_ns() && clock.monotonic_ns().value() == 0);
    source.advance(24'000'000);
    CHECK(clock.monotonic_ns().value() == time::nanoseconds_per_second);
    source.advance(12'000'000 + 3);
    CHECK(clock.monotonic_ns().value() == 1'500'000'125);
    auto deadline = clock.deadline_ticks(250'000'000);
    CHECK(deadline && deadline.value() == source.counter() + 6'000'000);
    CHECK(clock.deadline_ticks(1).value() == source.counter() + 1);
    CHECK(clock.deadline_ticks(125).value() == source.counter() + 3);
    source.advance(~u64{0} - source.counter());
    CHECK(!clock.deadline_ticks(1));
    CHECK(time::duration_ticks(1, ~u64{0}).value() == 18446744074ULL);
    CHECK(!time::duration_ticks(~u64{0}, ~u64{0}));
    CHECK(!time::duration_ticks(1, 0));
    using interrupt::IdleDeadline;
    CHECK(IdleDeadline{10}.ticks(10, {1000, 10}) == 0);
    CHECK(IdleDeadline{9}.ticks(10, {1000, 10}) == 0);
    CHECK(IdleDeadline{11}.ticks(10, {1000, 10}) == 1);
    CHECK(IdleDeadline{51}.ticks(10, {100000000, 1000000, 4}) == 5);
    CHECK(IdleDeadline{600'000'000'000}.ticks(0, interrupt::IdleTimer::clint()) == 6'000'000'000);
    IdleDeadline capped{~u64{0} - 1};
    const auto timer = interrupt::IdleTimer::booke();
    CHECK(capped.ticks(0, timer) == timer.maximum);
    CHECK(capped.ticks(capped.target - 1000000, timer) == 400000);
    CHECK(capped.ticks(capped.target, timer) == 0);
    sched::IdleWindow window;
    window.clock_changed();
    window.begin();
    CHECK(!window.valid());
    window.end();
    window.reviewing_clock();
    window.begin();
    CHECK(window.valid() && window.interrupt() && !window.valid() && !window.interrupt());
    window.end();
    CHECK(!window.interrupt());
    time::ModelClockSource zero(0);
    time::CalibratedClock<time::ModelClockSource> broken(zero);
    CHECK(broken.initialize().code() == StatusCode::invalid_argument);
    // Idle progression: the counter advances without any tick handler running.
    time::ModelClockSource mips(100'000'000);
    time::CalibratedClock<time::ModelClockSource> mips_clock(mips);
    CHECK(mips_clock.initialize().ok());
    mips.advance(50);
    CHECK(mips_clock.monotonic_ns().value() == 500);
}

static void check_interval_timer()
{
    using State = time::IntervalTimer::State;
    using Setting = time::TimerSetting;
    constexpr u64 ms = 1'000'000;
    time::IntervalTimer timer;
    timer.reset(false);
    CHECK(timer.get(0) == Setting{});
    // One shot: an expiry the step has not served yet still reports time left.
    timer.set(1000 * ms, {50 * ms, 0}, false);
    CHECK(timer.get(1010 * ms) == (Setting{40 * ms, 0}) && timer.itimer(1010 * ms) == (Setting{40 * ms, 0}));
    CHECK(!timer.expire(1049 * ms));
    CHECK(timer.get(1060 * ms).value == 1 && timer.itimer(1060 * ms).value == 1000);
    CHECK(timer.expire(1060 * ms) && timer.state() == State::disarmed && timer.preview(1060 * ms) == 0);
    CHECK(!timer.expire(2000 * ms) && timer.get(1070 * ms) == Setting{});
    // An interval timer queues one signal; held 3.5 intervals, it reports three
    // overruns and rearms on its original grid only after the dequeue.
    timer.set(0, {10 * ms, 10 * ms}, false);
    CHECK(timer.expire(10 * ms) && timer.state() == State::signalled && timer.preview(10 * ms) == 0);
    CHECK(!timer.expire(20 * ms) && timer.preview(45 * ms) == 3);
    CHECK(timer.itimer(45 * ms) == (Setting{0, 10 * ms}));
    timer.dequeued();
    CHECK(timer.state() == State::armed && timer.overrun() == 3 && timer.expiry() == 50 * ms);
    CHECK(timer.get(45 * ms) == (Setting{5 * ms, 10 * ms}));
    CHECK(timer.expire(50 * ms) && timer.preview(50 * ms) == 0);
    timer.dequeued();
    CHECK(timer.overrun() == 0 && timer.expiry() == 60 * ms);
    // timer_gettime moves a signalled timer past now and counts what it skipped.
    CHECK(timer.expire(60 * ms) && timer.get(85 * ms) == (Setting{5 * ms, 10 * ms}) && timer.expiry() == 90 * ms);
    CHECK(timer.preview(85 * ms) == 2);
    timer.dequeued();
    CHECK(timer.overrun() == 2 && timer.expiry() == 90 * ms);
    // SIGEV_NONE never expires; observing it forwards an interval timer.
    time::IntervalTimer quiet;
    quiet.reset(true);
    quiet.set(0, {10 * ms, 0}, false);
    CHECK(!quiet.expire(20 * ms) && quiet.get(20 * ms) == Setting{});
    quiet.set(0, {10 * ms, 10 * ms}, false);
    CHECK(quiet.get(35 * ms) == (Setting{5 * ms, 10 * ms}) && quiet.overrun() == 0);
    // Absolute and saturating settings; a zero value disarms and drops the interval.
    timer.set(100, {time::timer_horizon + 5, 7}, true);
    CHECK(timer.expiry() == time::timer_horizon && timer.interval() == 7);
    timer.set(time::timer_horizon - 1, {10, 0}, false);
    CHECK(timer.expiry() == time::timer_horizon);
    timer.set(0, {0, 10 * ms}, false);
    CHECK(timer.state() == State::disarmed && timer.interval() == 0);
    // A dropped ITIMER_REAL signal leaves the timer inactive with its interval.
    timer.set(0, {10, 10}, false);
    CHECK(timer.expire(10));
    timer.abandon();
    CHECK(timer.itimer(100) == (Setting{0, 10}) && !timer.expire(100));
    // Overrun counts clamp to INT_MAX; the rearm saturates at the horizon.
    timer.set(0, {1, 1}, false);
    CHECK(timer.expire(1) && timer.preview(time::timer_horizon) == time::timer_overrun_limit);
    timer.dequeued();
    CHECK(timer.overrun() == time::timer_overrun_limit && timer.expiry() == time::timer_horizon);
}

static void check_timer_codec()
{
    namespace lu = abi::linux_user;
    using X = lu::TimerCodec<lu::Profile::x86_64>;
    // itimerval: interval first, four longs of seconds and microseconds.
    std::array<u8, X::itimerval_bytes> v{};
    v[0] = 1;
    v[8] = 0x20;
    v[9] = 0xa1;
    v[10] = 0x07;
    v[25] = 0x10;
    auto decoded = X::decode_itimerval(v);
    CHECK(decoded && decoded.value() == (lu::TimerValue{1'500'000'000, 4'096'000}));
    v[8] = 0x40;
    v[9] = 0x42;
    v[10] = 0x0f;
    CHECK(!X::decode_itimerval(v));
    v = {};
    v[16] = 0xff;
    for (usize i = 17; i < 24; ++i)
    {
        v[i] = 0xff;
    }
    CHECK(!X::decode_itimerval(v));
    X::encode_itimerval(v, {1'500'000'999, 3});
    CHECK(v[0] == 1 && v[8] == 0x20 && v[9] == 0xa1 && v[10] == 0x07 && v[16] == 0 && v[24] == 0);
    // Big-endian 32-bit longs.
    using P = lu::TimerCodec<lu::Profile::ppc>;
    std::array<u8, P::itimerval_bytes> b{};
    P::encode_itimerval(b, {0, 2'000'001'000});
    CHECK(b[11] == 2 && b[15] == 1 && b[3] == 0 && b[7] == 0);
    // Legacy and time64 itimerspec on i386; time64 ignores the high nsec half.
    using I = lu::TimerCodec<lu::Profile::i386>;
    std::array<u8, 32> spec{};
    spec[8] = 5;
    spec[12] = 0xff;
    spec[13] = 0xc9;
    spec[14] = 0x9a;
    spec[15] = 0x3b;
    auto legacy = I::decode_itimerspec({spec.data(), 16}, lu::TimeFormat::legacy_timespec);
    CHECK(legacy && legacy.value() == (lu::TimerValue{0, 5'999'999'999}));
    spec[12] = 0x00;
    spec[13] = 0xca;
    CHECK(!I::decode_itimerspec({spec.data(), 16}, lu::TimeFormat::legacy_timespec));
    spec = {};
    spec[16] = 2;
    spec[24] = 7;
    spec[28] = 0xff;
    spec[31] = 0xff;
    auto wide = I::decode_itimerspec(spec, lu::TimeFormat::kernel_timespec);
    CHECK(wide && wide.value() == (lu::TimerValue{0, 2'000'000'007}));
    // A legacy record keeps the low 32 bits of the seconds, like put_old_timespec32.
    CHECK(I::encode_itimerspec({spec.data(), 16}, lu::TimeFormat::legacy_timespec, {0, 4'294'967'301'000'000'000ULL}));
    CHECK(spec[8] == 5 && spec[9] == 0 && spec[12] == 0);
    // sigevent: the value word in target order, then signo, notify and tid.
    std::array<u8, X::sigevent_bytes> event{};
    event[0] = 0x88;
    event[7] = 0x11;
    event[8] = 40;
    event[12] = 4;
    event[16] = 0x39;
    event[17] = 0x30;
    const auto x = X::decode_sigevent(event);
    CHECK(x.value == 0x1100000000000088ULL && x.signal == 40 && x.notify == 4 && x.thread == 12345);
    using M = lu::TimerCodec<lu::Profile::mips64>;
    std::array<u8, M::sigevent_bytes> big{};
    big[3] = 7;
    big[11] = 50;
    big[15] = 0;
    const auto m = M::decode_sigevent(big);
    CHECK(m.value == (u64{7} << 32) && m.signal == 50 && m.notify == 0);
}

static void check_timer_records()
{
    using Queue = sched::PendingSignals<64>;
    Queue queue;
    CHECK(queue.reset({1, 1, 1}));
    CHECK(queue.enqueue_timer(14, 3, 0, 99) == Queue::Enqueue::queued);
    CHECK(queue.timer_queued(14, 3) && !queue.timer_queued(14, 4) && !queue.timer_queued(15, 3));
    // A legacy signal number holds one record: a second timer's record coalesced.
    CHECK(queue.enqueue_timer(14, 4, 0, 0) == Queue::Enqueue::coalesced);
    CHECK(queue.refresh_timer(14, 3, 5) && !queue.refresh_timer(14, 4, 5) && !queue.refresh_timer(14, 3, -1));
    Queue::Delivery delivery;
    CHECK(queue.peek({}, delivery));
    CHECK(delivery.info == (sched::PendingSignalInfo{14, -2, 0, 0, 0, 3, 5, 99}));
    CHECK(queue.enqueue_timer(40, 1, 0, 0) == Queue::Enqueue::queued);
    CHECK(queue.enqueue_timer(40, 2, 0, 0) == Queue::Enqueue::queued);
    queue.discard_timer(40, 1);
    CHECK(!queue.timer_queued(40, 1) && queue.timer_queued(40, 2));
    CHECK(queue.enqueue({41, -6, 7, 8}) == Queue::Enqueue::queued);
    queue.discard_timers();
    CHECK(!queue.timer_queued(14, 3) && !queue.timer_queued(40, 2));
    CHECK(
        queue.peek({}, delivery) && delivery.info.signal == 41 && queue.consume(delivery) && !queue.peek({}, delivery)
    );
    // Generic senders cannot forge timer records or timer payloads.
    CHECK(queue.enqueue({40, -2, 0, 0}) == Queue::Enqueue::invalid);
    CHECK(queue.enqueue({40, -6, 1, 2, 0, 3}) == Queue::Enqueue::invalid);
    CHECK(queue.enqueue_timer(40, -1, 0, 0) == Queue::Enqueue::invalid);
    // MIPS numbers SI_TIMER -3; -2 is SI_ASYNCIO there.
    sched::PendingSignals<128> mips;
    CHECK(mips.reset({1, 1, 1}) && mips.enqueue_timer(40, 0, 1, 0) == sched::PendingSignals<128>::Enqueue::queued);
    sched::PendingSignals<128>::Delivery mips_delivery;
    CHECK(mips.peek({}, mips_delivery) && mips_delivery.info.code == -3);
    CHECK(!(sched::PendingSignalInfo{40, -2, 0, 0, 0, 1}).valid(128));
    // SI_TIMER siginfo: si_tid, si_overrun and the value word after the header.
    using X = user::native::SignalInfoCodec<abi::linux_user::Profile::x86_64>;
    std::array<std::byte, 128> bytes{};
    const sched::PendingSignalInfo timer{40, -2, 0, 0, 0, 5, 3, 0x1122334455667788ULL};
    CHECK(X::encode(timer, bytes) && X::frame_valid(timer));
    CHECK(bytes[0] == std::byte{40} && bytes[8] == std::byte{0xfe} && bytes[11] == std::byte{0xff});
    CHECK(
        bytes[16] == std::byte{5} && bytes[20] == std::byte{3} && bytes[24] == std::byte{0x88}
        && bytes[31] == std::byte{0x11}
    );
    using I = user::native::SignalInfoCodec<abi::linux_user::Profile::i386>;
    CHECK(
        I::encode(timer, bytes) && bytes[12] == std::byte{5} && bytes[16] == std::byte{3}
        && bytes[20] == std::byte{0x88} && bytes[23] == std::byte{0x55} && bytes[24] == std::byte{0}
    );
    using B = user::native::SignalInfoCodec<abi::linux_user::Profile::mips64>;
    const sched::PendingSignalInfo big{40, -3, 0, 0, 0, 5, 3, 0x0000000700000000ULL};
    CHECK(B::encode(big, bytes) && bytes[3] == std::byte{40} && bytes[7] == std::byte{0xfd});
    CHECK(
        bytes[19] == std::byte{5} && bytes[23] == std::byte{3} && bytes[27] == std::byte{7} && bytes[31] == std::byte{0}
    );
    // ITIMER_REAL sends SIGALRM as SI_KERNEL; other kernel signals keep their gate.
    CHECK(
        X::frame_valid(sched::PendingSignalInfo{14, 128, 0, 0})
        && !X::frame_valid(sched::PendingSignalInfo{10, 128, 0, 0})
    );
}

namespace ok::time
{
struct HostedHistogram
{
    static void check()
    {
        LatencyHistogram samples;
        samples.record(1);
        samples.count_ = samples.buckets_[1] = (u64{1} << 32) - 1;
        samples.record(1);
        samples.record(2);
        CHECK(samples.count() == (u64{1} << 32) + 1 && samples.percentile(999) == 1);
        samples.count_ = ~u64{0};
        samples.buckets_[1] = samples.count_ / 2;
        samples.buckets_[2] = samples.count_ - samples.buckets_[1];
        samples.record(3);
        CHECK(samples.count() == ~u64{0} && samples.maximum() == 2);
        CHECK(samples.percentile(499) == 1 && samples.percentile(500) == 2 && samples.percentile(1000) == 2);
    }
};
} // namespace ok::time

static void check_latency_histogram()
{
    // Counter ticks to nanoseconds: exact on the boards' rates, no wrap.
    CHECK(time::ticks_to_nanoseconds(1, 1193182) == 838 && time::ticks_to_nanoseconds(1193182, 1193182) == 1000000000);
    CHECK(time::ticks_to_nanoseconds(3, 10000000) == 300 && time::ticks_to_nanoseconds(4000000, 400000000) == 10000000);
    CHECK(time::ticks_to_nanoseconds(25, 62500000) == 400 && time::ticks_to_nanoseconds(7, 0) == 0);
    CHECK(time::ticks_to_nanoseconds(~u64{0}, 1) == ~u64{0});
    CHECK(time::ticks_to_nanoseconds(u64{3} << 62, 3000000000) == 4611686018427387904ULL);
    // Buckets: exact below 8, then eight per octave, each value in its bucket.
    using H = time::LatencyHistogram;
    CHECK(H::index(0) == 0 && H::index(7) == 7 && H::index(8) == 8 && H::index(15) == 15 && H::index(16) == 16);
    CHECK(H::index(17) == 16 && H::index(18) == 17 && H::index(0xffffffffu) == H::bucket_count - 1);
    CHECK(H::index(u64{1} << 40) == H::bucket_count - 1);
    for (u64 value : {u64{8}, u64{9}, u64{100}, u64{1000}, u64{65535}, u64{1000000}, u64{999999999}, u64{0xefffffff}})
    {
        const auto bucket = H::index(value);
        CHECK(H::upper_bound(bucket) >= value && (bucket == 0 || H::upper_bound(bucket - 1) < value));
        CHECK(H::upper_bound(bucket) - value <= value / 8);
    }
    H histogram;
    CHECK(histogram.count() == 0 && histogram.percentile(500) == 0 && histogram.mean() == 0);
    for (u64 value = 1; value <= 100; ++value)
    {
        histogram.record(value * 1000);
    }
    CHECK(histogram.count() == 100 && histogram.minimum() == 1000 && histogram.maximum() == 100000);
    CHECK(histogram.mean() == 50500);
    const auto median = histogram.percentile(500), tail = histogram.percentile(990);
    CHECK(median >= 50000 && median <= 50000 + 50000 / 8 && tail >= 99000 && tail <= 100000);
    CHECK(histogram.percentile(1000) == 100000 && histogram.percentile(1) >= 1000 && histogram.percentile(1) <= 1023);
    histogram.record(u64{5} << 32); // Past the buckets: the maximum stays exact.
    CHECK(histogram.maximum() == u64{5} << 32 && histogram.percentile(1000) == u64{5} << 32);
    // The service converts each architecture's ticks and counts driver waits.
    interrupt::record_timer_latency(interrupt::TimerWake::idle, 12, 1193182);
    interrupt::record_timer_latency(interrupt::TimerWake::user, 40, 10000000);
    interrupt::record_timer_latency(interrupt::TimerWake::user, 2, 10000000);
    CHECK(
        interrupt::timer_latency(interrupt::TimerWake::idle).count() == 1
        && interrupt::timer_latency(interrupt::TimerWake::idle).maximum() == 10057
    );
    CHECK(
        interrupt::timer_latency(interrupt::TimerWake::user).count() == 2
        && interrupt::timer_latency(interrupt::TimerWake::user).minimum() == 200
        && interrupt::timer_latency(interrupt::TimerWake::user).maximum() == 4000
    );
    const auto& saved = interrupt::timer_latency(interrupt::TimerWake::idle);
    std::thread writer(
        []
        {
            const smp::ScopedHostedCpu remote{1};
            for (usize n = 0; n < 10000; ++n)
            {
                interrupt::record_timer_latency(interrupt::TimerWake::idle, 1, 1000000000);
            }
        }
    );
    for (usize n = 0; n < 1000; ++n)
    {
        const auto snapshot = interrupt::timer_latency(interrupt::TimerWake::idle);
        CHECK(snapshot.percentile(1000) == snapshot.maximum());
    }
    writer.join();
    CHECK(saved.count() == 1 && interrupt::timer_latency(interrupt::TimerWake::idle).count() == 10001);
    using namespace interrupt;
    CHECK(start_platform_irqs());
    int owner{};
    const auto handler = +[](void*, IrqLine) {};
    DeviceIrq<DeviceWait::block> block(owner, handler);
    DeviceIrq<DeviceWait::transmit> nic(owner, handler);
    {
        DeviceBinding::RequestGate::Guard guard(block.request_gate());
        CHECK(guard.status());
        DeviceCompletion poll(block);
        CHECK(!poll.interrupt_mode());
        count_device_wait(poll);
        CHECK(bind_device_irq(block, 9, IrqTrigger::level));
        for (usize n = 0; n < 2; ++n)
        {
            DeviceCompletion immediate(block);
            CHECK(immediate.interrupt_mode());
            count_device_wait(immediate);
            count_device_wait(immediate);
        }
        CHECK(unbind_device_irq(block));
    }
    {
        const net::ServiceScope service;
        CHECK(bind_device_irq(nic, 10, IrqTrigger::level));
        DeviceCompletion immediate(nic);
        count_device_wait(immediate);
        CHECK(unbind_device_irq(nic));
    }
    CHECK(
        interrupt::device_wait_statistics(interrupt::DeviceWait::block).interrupt == 2
        && interrupt::device_wait_statistics(interrupt::DeviceWait::block).polled == 1
    );
    CHECK(
        interrupt::device_wait_statistics(interrupt::DeviceWait::entropy).interrupt == 0
        && interrupt::device_wait_statistics(interrupt::DeviceWait::transmit).interrupt == 1
    );
}

// A CPU holding the BKL cannot exclude a completion on another CPU.
static void check_platform_drain()
{
    using namespace interrupt;
    using Lock = smp::RankedSpinLock<smp::LockRank::device>;

    struct Device
    {
        Lock lock{};
        unsigned pending{1}, completed{}, discarded{};
        bool held{};
    } device;

    const auto complete = +[](void* data, IrqLine)
    {
        auto& state = *static_cast<Device*>(data);
        Lock::Guard guard(state.lock);
        state.held = smp::kernel_lock.owned_by_current_cpu();
        if (state.pending)
        {
            --state.pending;
            ++state.completed;
        }
    };
    const auto violations = test::lock_violations();
    {
        smp::BklGuard boot;
        CHECK(start_platform_irqs() && bind_platform_irq(3, IrqTrigger::level, complete, &device));
    }
    const auto remote_irq = []
    {
        smp::ScopedHostedCpu secondary(1);
        ok_interrupt_top_half(3);
    };
    auto& work = smp::return_work[0];
    work.begin();
    CHECK(work.try_idle());
    smp::detail::online.store(0b11);
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept { ++model_ipis[cpu]; };
    const auto before = model_ipis[0];
    remote_irq();
    const auto expected = before + (smp::concurrent_locks ? 1 : 0);
    CHECK(work.pending() && model_ipis[0] == expected);

    smp::BklGuard boot;
    CHECK(drain_platform_irqs() == 1 && device.held && device.completed == 1);
    work.begin();
    remote_irq();
    CHECK(!work.try_idle() && model_ipis[0] == expected);
    smp::detail::ipi_sender = nullptr;
    smp::detail::online.store(1);
    smp::cpu_record(0).ipi_pending.store(0);
    test::race(
        3,
        [&](smp::CpuId cpu)
        {
            if (cpu == 1)
            {
                CHECK(drain_platform_irqs() == 1);
                return;
            }
            Lock::Guard guard(device.lock);
            if (cpu == 2)
            {
                ++device.pending;
            }
            else
            {
                device.discarded += device.pending;
                device.pending = 0;
            }
        }
    );
    CHECK(!device.held && device.completed + device.pending + device.discarded == 2);
    CHECK(unbind_platform_irq(3, complete, &device) && test::lock_violations() == violations);
}

static void check_device_removal()
{
    using namespace interrupt;
    CHECK(start_platform_irqs());
    int calls{};
    DeviceIrq<DeviceWait::entropy> target(calls, +[](void* p, IrqLine) { ++*static_cast<int*>(p); });
    const auto earlier =
        +[](void* p, IrqLine) { CHECK(unbind_device_irq(*static_cast<DeviceBinding*>(p)).code() == StatusCode::busy); };
    CHECK(bind_platform_irq(10, IrqTrigger::level, earlier, static_cast<DeviceBinding*>(&target)));
    CHECK(target.request_gate().enter());
    CHECK(bind_device_irq(target, 10, IrqTrigger::level));
    ok_interrupt_top_half(10);
    CHECK(drain_platform_irqs() == 1 && calls == 1 && target.bound());
    CHECK(unbind_device_irq(target));
    CHECK(bind_device_irq(target, 10, IrqTrigger::level) && unbind_device_irq(target));
    target.request_gate().leave();
    CHECK(unbind_platform_irq(10, earlier, static_cast<DeviceBinding*>(&target)));
}

static void check_network_binding()
{
    CHECK(interrupt::start_platform_irqs());
    smp::arm_bkl_checks();
    auto& violations = smp::kernel_cpus[0].bkl_asserts;
    const auto before = violations.load();
    using namespace interrupt;
    int nic{}, rng{}, disk{};
    const auto handler = +[](void* context, IrqLine) { ++*static_cast<int*>(context); };
    DeviceIrq<DeviceWait::transmit> network(nic, handler);
    DeviceIrq<DeviceWait::entropy> entropy(rng, handler);
    DeviceIrq<DeviceWait::block> block(disk, handler);
    {
        const net::ServiceScope poller;
        CHECK(net::service_gate.owned_by_current_cpu() && !smp::kernel_lock.owned_by_current_cpu());
        CHECK(bind_device_irq(network, 7, IrqTrigger::level));
        CHECK(!bind_device_irq(entropy, 8, IrqTrigger::level));
        CHECK(block.request_gate().enter());
        CHECK(!bind_device_irq(entropy, 8, IrqTrigger::level));
        CHECK(!platform_irq_bound(8));
        block.request_gate().leave();
        CHECK(entropy.request_gate().enter());
        CHECK(bind_device_irq(entropy, 8, IrqTrigger::level));
        CHECK(!unbind_platform_irq(8, handler, &rng) && entropy.bound() && platform_irq_bound(8));
        CHECK(!bind_device_irq(entropy, 9, IrqTrigger::level));
        ok_interrupt_top_half(8);
        CHECK(drain_platform_irqs() == 1 && rng == 1 && !disk && !nic);
        CHECK(unbind_device_irq(entropy));
        entropy.request_gate().leave();
        CHECK(violations.load() == before);
        CHECK(bind_platform_irq(8, IrqTrigger::level, handler, &rng).code() == StatusCode::denied);
        CHECK(!platform_irq_bound(8) && violations.load() == before + 1);
        CHECK(unbind_device_irq(network));
    }
    CHECK(!bind_device_irq(network, 7, IrqTrigger::level));
    // A caller without either hold still trips the annotation.
    static_cast<void>(interrupt::bind_platform_irq(7, interrupt::IrqTrigger::level, nullptr, nullptr));
    CHECK(violations.load() == before + 2);
}

static void check_concurrent_events()
{
    using namespace interrupt;
    constexpr auto input = EventSource::input, network = EventSource::network;
    static_assert(
        std::same_as<decltype(EventStatistics::posted), u64> && std::same_as<decltype(EventStatistics::served), u64>
        && std::same_as<decltype(EventStatistics::polled), u64>
    );
    constexpr u64 carry = u64{1} << 32;
    SplitEventCounter split{carry - 1000};
    std::thread writer(
        [&]
        {
            for (usize i = 0; i < 2000; ++i)
            {
                split.increment();
            }
        }
    );
    u64 previous = carry - 1000;
    for (usize i = 0; i < 2000; ++i)
    {
        const auto value = split.read();
        CHECK(previous <= value && value <= carry + 1000);
        previous = value;
    }
    writer.join();
    CHECK(split.read() == carry + 1000);
    constexpr usize rounds = 20000;
    const auto before = event_statistics(network);
    CHECK(before.driven && !event_driven(input));
    const auto produce = [&](smp::CpuId cpu)
    {
        const smp::ScopedHostedCpu hosted{cpu};
        drive_events(input);
        for (usize n = 0; n < rounds; ++n)
        {
            post_event(input);
            post_event(network);
        }
    };
    std::thread keyboard(produce, 1);
    std::thread pointer(produce, 2);
    usize served = 0;
    for (usize n = 0; n < rounds; ++n)
    {
        // The network executor reposts its backlog while handlers post.
        post_event(network);
        CHECK(take_event(network));
        if (event_driven(input))
        {
            served += take_event(input);
        }
        const auto snapshot = event_statistics(input);
        CHECK(snapshot.posted <= 2 * rounds && snapshot.served == served);
    }
    keyboard.join();
    pointer.join();
    served += take_event(input);
    static_cast<void>(take_event(network));
    const auto keys = event_statistics(input);
    const auto frames = event_statistics(network);
    CHECK(keys.driven && keys.posted == 2 * rounds && keys.served == served);
    CHECK(frames.posted == before.posted + 3 * rounds && !events_posted());
}

// Merge both ordered streams, including a delayed scan and a delayed IPI.
// The controller holds an IPI until the CPU accepts it. There is no tick.
static void check_interleavings()
{
    struct State
    {
        unsigned waiter{}, producer{};
        bool ready{}, changed{}, registered{}, send{}, pending{}, asleep{}, done{};
    };

    usize schedules{}, vetoes{}, wakes{};
    const auto explore = [&](auto&& visit, State state) -> void
    {
        if (state.producer == 4 && state.waiter == 5)
        {
            ++schedules;
            CHECK(state.done || (state.asleep && state.pending));
            vetoes += state.done;
            wakes += state.asleep;
            return;
        }
        if (state.waiter < 5)
        {
            auto next = state;
            switch (next.waiter++)
            {
                case 0:
                    next.done = next.ready;
                    break; // After observe().
                case 1:
                    next.registered = !next.done;
                    break;
                case 2:
                    break; // Program the deadline.
                case 3:
                    next.done |= next.changed;
                    break;
                case 4:
                    next.asleep = !next.done;
                    break;
            }
            visit(visit, next);
        }
        if (state.producer < 4)
        {
            switch (state.producer++)
            {
                case 0:
                    state.ready = true;
                    break;
                case 1:
                    state.changed = true;
                    break;
                case 2:
                    state.send = state.registered;
                    break;
                case 3:
                    state.pending = state.send;
                    break;
            }
            visit(visit, state);
        }
    };
    explore(explore, {});
    CHECK(schedules == 126 && vetoes && wakes);
}

static void check_event_wait()
{
    using namespace interrupt;
    static EventSequence event;
    static unsigned stage, halts;
    static const auto signal = []
    {
        const smp::ScopedHostedCpu remote(2);
        signal_event(event);
    };
    smp::detail::online.store(7);
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept { ++model_ipis[cpu]; };
    smp::detail::ipi_wake = []() noexcept { ok_interrupt_wake(); };
    idle_now = 10;
    const auto ticks = platform_irq_statistics().ticks;
    model_wait = [](WaitStage point)
    {
        if (stage == 1 + static_cast<unsigned>(point))
        {
            signal();
        }
        if (point == WaitStage::admitted)
        {
            CHECK(stage == 3 && !halts++);
            CHECK(smp::receive_ipi() & smp::ipi_device);
        }
    };
    // The 8259 only reaches CPU 0. An IPI-only event is still usable.
    {
        const smp::ScopedHostedCpu here(1);
        model_routed = false;
        stage = 3;
        halts = 0;
        CHECK(!wait_for_event(event, event.observe(), 100, 7));
        CHECK(!wait_for_event(event, event.observe(), ~u64{0}, 7));
        CHECK(!wait_for_event(event, event.observe(), ~u64{0}));
        CHECK(!halts && wait_for_event(event, event.observe(), ~u64{0}, software_event) && halts == 1);
    }
    model_routed = true;
    for (smp::CpuId cpu : {0, 1})
    {
        const smp::ScopedHostedCpu here(cpu);
        for (stage = 0; stage < 4; ++stage)
        {
            halts = 0;
            const auto expected = event.observe();
            smp::cpu_record(cpu).ipi_pending.store(0);
            if (!stage)
            {
                signal();
            }
            CHECK(wait_for_event(event, expected, 100));
            CHECK(halts == (stage == 3) && event.observe() == expected + 1);
            const auto sent = model_ipis[cpu];
            signal();
            CHECK(sent == model_ipis[cpu]); // No stale registration.
        }
    }
    // Both CPUs can commit on the same event. Only its producer runs next.
    model_wait = [](WaitStage point)
    {
        if (point == WaitStage::admitted)
        {
            if (!smp::current_cpu())
            {
                const smp::ScopedHostedCpu other(1);
                CHECK(wait_for_event(event, event.observe(), ~u64{0}));
            }
            else
            {
                signal();
            }
            CHECK(smp::receive_ipi() & smp::ipi_device);
        }
    };
    CHECK(wait_for_event(event, event.observe(), 100));

    // An earlier head can have its IPI consumed before the halt.
    sched::idle_window.begin();
    model_wait = [](WaitStage point)
    {
        CHECK(point != WaitStage::admitted);
        if (point == WaitStage::armed)
        {
            const smp::ScopedHostedCpu other(1);
            CHECK(sched::idle_window.earlier(true));
        }
    };
    CHECK(wait_for_event(event, event.observe(), 100));
    sched::idle_window.end();

    // Expiry during timer programming and a signal on a spurious retry.
    model_wait = [](WaitStage point)
    {
        CHECK(point != WaitStage::admitted);
        if (point == WaitStage::armed)
        {
            idle_now = 100;
        }
    };
    CHECK(wait_for_event(event, event.observe(), 100));
    halts = 0;
    model_wait = [](WaitStage point)
    {
        if (point == WaitStage::admitted)
        {
            CHECK(!halts++);
        }
        if (point == WaitStage::armed && halts)
        {
            signal();
        }
    };
    CHECK(wait_for_event(event, event.observe(), 200) && halts == 1);

    // The storage callback ran and the router is already empty. A new
    // scheduler turn has also consumed the top half's return-work mark.
    static unsigned calls{};
    DeviceIrq<DeviceWait::block> disk(calls, +[](void*, IrqLine) { ++calls; });
    CHECK(disk.request_gate().enter() && bind_device_irq(disk, 7, IrqTrigger::level));
    DeviceCompletion request(disk);
    begin_housekeeping();
    {
        const smp::ScopedHostedCpu other(2);
        ok_interrupt_top_half(7);
        CHECK(drain_platform_irqs() == 1 && calls == 1);
    }
    model_wait = [](WaitStage point) { CHECK(point != WaitStage::admitted); };
    CHECK(!platform_irq_pending() && request.wait(200));
    CHECK(unbind_device_irq(disk));
    disk.request_gate().leave();
    auto& work = smp::return_work[0];
    work.begin();
    sched::idle_window.begin();
    CHECK(idle_until_interrupt(~u64{0}));
    sched::idle_window.end();

    static EventSource source;
    for (const auto input : {EventSource::console, EventSource::network})
    {
        source = input;
        for (stage = 2; stage <= 3; ++stage)
        {
            smp::cpu_record(0).ipi_pending.store(0);
            work.begin();
            begin_housekeeping();
            sched::idle_window.begin();
            model_wait = [](WaitStage point)
            {
                if (stage == 1 + static_cast<unsigned>(point))
                {
                    const smp::ScopedHostedCpu remote(1);
                    post_event(source);
                }
                if (point == WaitStage::admitted)
                {
                    CHECK(stage == 3 && (smp::receive_ipi() & smp::ipi_device));
                }
            };
            CHECK(idle_until_interrupt(~u64{0}) && take_event(input));
            sched::idle_window.end();
        }
    }
    static std::atomic<bool> active, closed;
    closed = true;
    active = true;
    model_wait = [](WaitStage point)
    {
        CHECK(point != WaitStage::admitted);
        if (point == WaitStage::armed)
        {
            const smp::ScopedHostedCpu remote(1);
            finish_step(active, closed);
        }
    };
    CHECK(wait_for_event(step_exit, step_exit.observe(), 200, software_event) && !active);
    CHECK(platform_irq_statistics().ticks == ticks);
    model_routed = false;
    model_wait = nullptr;
    smp::detail::ipi_sender = nullptr;
    smp::detail::ipi_wake = nullptr;
    smp::detail::online.store(1);
    smp::cpu_record(0).ipi_pending.store(0);
    work.begin();
}

static void check_irq_poll()
{
    using namespace interrupt;

    struct Queue
    {
        usize records{}, consumed{}, rearmed{};
        bool enabled{true}, race{}, edge{};
        u64 cost{}, suppress_cost{};
        DeviceIrq<DeviceWait::block> binding{*this, handle};

        static void notify(void* owner, bool enabled)
        {
            auto& q = *static_cast<Queue*>(owner);
            q.enabled = enabled;
            if (!enabled)
            {
                idle_now += q.suppress_cost;
            }
            if (enabled)
            {
                ++q.rearmed;
                if (q.race)
                {
                    q.race = false;
                    ++q.records;
                }
            }
        }

        static bool pending(void* owner)
        {
            return static_cast<Queue*>(owner)->records != 0;
        }

        static bool one(void* owner)
        {
            auto& q = *static_cast<Queue*>(owner);
            CHECK(!q.enabled);
            if (!q.records)
            {
                return false;
            }
            if (q.edge)
            {
                q.edge = false;
                ok_interrupt_top_half(7);
            }
            ++q.consumed;
            --q.records;
            idle_now += q.cost;
            return true;
        }

        static void handle(void* owner, IrqLine)
        {
            auto& q = *static_cast<Queue*>(owner);
            CHECK(poll_device_irq(q.binding, {notify, one, pending, 3, 100}));
        }
    } q;

    unsigned peer{};
    const auto handler = +[](void* context, IrqLine) { ++*static_cast<unsigned*>(context); };
    smp::detail::online.store(3);
    CHECK(bind_platform_irq(7, IrqTrigger::level, handler, &peer));
    CHECK(platform_irq_target(7) == 1);
    CHECK(q.binding.request_gate().enter() && bind_device_irq(q.binding, 7, IrqTrigger::level));
    CHECK(!poll_device_irq(q.binding, {Queue::notify, Queue::one, Queue::pending}));
    q.records = 6;
    ok_interrupt_top_half(7);
    CHECK(drain_platform_irqs() == 1 && q.consumed == 3 && !q.enabled && peer == 1);
    CHECK(platform_irq_pending());
    q.cost = 100;
    CHECK(drain_platform_irqs() == 1 && q.consumed == 4 && !q.enabled && peer == 1);
    q.cost = 0;
    q.race = true;
    CHECK(drain_platform_irqs() == 1 && q.records == 1 && !q.enabled && peer == 1);
    CHECK(drain_platform_irqs() == 1 && q.enabled && q.rearmed == 2 && q.consumed == 7);
    CHECK(!platform_irq_pending() && peer == 1);
    q.records = 5;
    q.edge = true;
    ok_interrupt_top_half(7);
    CHECK(drain_platform_irqs() == 1 && q.records == 2 && peer == 2);
    CHECK(drain_platform_irqs() == 1 && q.enabled && !q.records && peer == 3);
    // Suppression alone exceeds the time limit on every batch.
    q.suppress_cost = 101;
    q.records = 3;
    ok_interrupt_top_half(7);
    CHECK(drain_platform_irqs() == 1 && q.records == 2 && !q.enabled);
    CHECK(drain_platform_irqs() == 1 && q.records == 1 && !q.enabled);
    CHECK(drain_platform_irqs() == 1 && q.records == 0 && q.enabled);
    q.suppress_cost = 0;

    // Fresh assertions are held by the controller until the kernel serves it.
    unsigned unrelated{};
    CHECK(bind_platform_irq(8, IrqTrigger::level, handler, &unrelated));
    q.records = 12;
    ok_interrupt_top_half(7);
    CHECK(drain_platform_irqs() == 1 && q.records == 9 && !q.enabled);
    const auto previous = peer;
    static IrqLine asserted{};
    model_controller = []
    {
        CHECK(asserted);
        ok_interrupt_top_half(std::exchange(asserted, 0));
    };
    asserted = 7;
    CHECK(drain_platform_irqs() == 1 && !asserted && peer == previous + 1 && q.records == 6);
    asserted = 8;
    model_wait = [](WaitStage stage) { CHECK(stage == WaitStage::published); };
    DeviceCompletion request(q.binding);
    CHECK(request.wait(~u64{0}) && !asserted && unrelated == 1 && q.records == 3);
    model_controller = nullptr;
    model_wait = nullptr;
    CHECK(drain_platform_irqs() == 1 && q.enabled && !q.records);
    CHECK(unbind_platform_irq(8, handler, &unrelated));

    // The waiter registers after the line completion, while the remote
    // drainer owns the summary. Only republication can end this halt.
    static std::atomic<unsigned> phase{};
    static EventSequence progress;
    smp::detail::online.store(3);
    smp::detail::ipi_sender = [](smp::CpuId cpu, u64) noexcept { CHECK(cpu == 0); };
    smp::detail::ipi_wake = []() noexcept { ok_interrupt_wake(); };
    const auto ticks = platform_irq_statistics().ticks;
    for (const auto line : {IrqLine{7}, IrqLine{max_irq_lines}})
    {
        phase = 0;
        q.records = 4;
        smp::return_work[0].begin();
        smp::cpu_record(0).ipi_pending.store(0);
        model_completed = [](IrqLine done)
        {
            CHECK(done == 7 && !platform_irq_pending());
            phase = 1;
            while (phase.load() != 2)
            {
                std::this_thread::yield();
            }
        };
        model_wait = [](WaitStage stage)
        {
            if (stage == WaitStage::admitted)
            {
                CHECK(!platform_irq_pending() && !smp::cpu_record(0).ipi_pending.load());
                phase = 2;
                while (phase.load() != 3)
                {
                    std::this_thread::yield();
                }
                CHECK(platform_irq_pending() && (smp::receive_ipi() & smp::ipi_device));
            }
        };
        std::thread drain(
            []
            {
                const smp::ScopedHostedCpu other(1);
                ok_interrupt_top_half(7);
                CHECK(drain_platform_irqs() == 1);
                phase = 3;
            }
        );
        while (!phase.load())
        {
            std::this_thread::yield();
        }
        CHECK(!q.enabled && q.records == 1);
        CHECK(wait_for_event(progress, progress.observe(), ~u64{0}, line));
        CHECK(phase == 3);
        drain.join();
        CHECK(platform_irq_target(7) == 1);
        model_completed = nullptr;
        CHECK(drain_platform_irqs() == 1 && q.enabled && !q.records);
    }
    CHECK(platform_irq_statistics().ticks == ticks);
    smp::detail::online.store(1);
    smp::detail::ipi_sender = nullptr;
    smp::detail::ipi_wake = nullptr;
    model_wait = nullptr;
    const auto before_remove = peer;
    q.records = 4;
    ok_interrupt_top_half(7);
    CHECK(drain_platform_irqs() == 1 && platform_irq_pending());
    CHECK(unbind_device_irq(q.binding));
    q.binding.request_gate().leave();
    static_cast<void>(drain_platform_irqs());
    CHECK(!platform_irq_pending() && peer == before_remove + 1 && q.records == 1);
    CHECK(unbind_platform_irq(7, handler, &peer));
}

static void check_final_flush()
{
    using namespace interrupt;
    const auto initial = device_wait_statistics(DeviceWait::block);
    static int disk{};
    static DeviceIrq<DeviceWait::block> block(disk, +[](void*, IrqLine) {});
    {
        const smp::ScopedHostedCpu secondary{1};
        DeviceBinding::RequestGate::Guard guard(block.request_gate());
        CHECK(guard.status() && bind_device_irq(block, 9, IrqTrigger::level));
        model_wait = [](WaitStage) { CHECK(false); };
        DeviceCompletion fallback(block);
        CHECK(fallback.interrupt_mode() && !fallback.wait());
        model_wait = nullptr;
        CHECK(!fallback.interrupt_mode() && block.bound());
        count_device_wait(fallback);
    }
    const auto before = device_wait_statistics(DeviceWait::block);
    CHECK(before.interrupt == initial.interrupt && before.polled == initial.polled + 1);
    CHECK(retire_platform_irqs());
    CHECK(platform_irq_bound(9) && !wait_for_line(9));
    DeviceBinding::RequestGate::Guard guard(block.request_gate());
    CHECK(guard.status());
    DeviceCompletion flush(block);
    count_device_wait(flush);
    const auto after = device_wait_statistics(DeviceWait::block);
    CHECK(after.interrupt == before.interrupt && after.polled == before.polled + 1);
}

static void check_rescue_reset()
{
    using namespace driver::qemu_virt;
    VirtioInputDevice absent;
    VirtioPciInputDevice<0> missing;
    CHECK(absent.shutdown(false) && absent.shutdown(true) && missing.shutdown(true));

    struct Input
    {
        usize writes{}, reads{}, acknowledge{};

        Status shutdown(bool stop)
        {
            return stop ? reset_input_transport([&] { ++writes; }, [&] { return ++reads != acknowledge; }) : Status{};
        }
    };

    Input keys{}, mouse{0, 0, 3};
    CHECK(shutdown_inputs(keys, mouse, false) && !keys.writes && !mouse.writes);
    CHECK(!shutdown_inputs(keys, mouse, true));
    CHECK(keys.writes == 1 && keys.reads == 65536 && mouse.writes == 1 && mouse.reads == 3);
}

int main()
{
    CHECK(user::native::device_poll_deadline(~u64{0}) == 10'000'000);
    idle_reads = 0;
    check_idle_wake();
    check_cpu_snapshots();
    check_rescue_reset();
    check_entry_pic();
    check_irq_router();
    check_irq_retirement();
    check_irq_retirement_race();
    check_irq_routing();
    check_irq_retarget_away();
    check_irq_follow_against_leave();
    check_live_binding_report();
    check_irq_router_concurrency();
    check_irq_unbind_waits_for_running();
    check_irq_self_unbind();
    check_irq_flood_bounded();
    check_wait_queue();
    check_wait_queue_enlist();
    check_wake_source();
    check_event_sources();
    check_network_event_race();
    check_console_ring();
    // Drives the console source, which check_console_ring() expects undriven.
    check_event_consumer_ipi();
    check_audio_reposts();
    check_one_shots();
    check_calibrated_clock();
    check_interval_timer();
    check_timer_codec();
    check_timer_records();
    time::HostedHistogram::check();
    check_latency_histogram();
    check_pit();
    check_calibration();
    check_platform_drain();
    check_device_removal();
    check_interleavings();
    check_event_wait();
    check_irq_poll();
    check_network_binding();
    check_concurrent_events();
    CHECK(user::native::device_poll_deadline(~u64{0}) == ~u64{0});
    display_due = true;
    CHECK(user::native::device_poll_deadline(~u64{0}) == idle_now + 10'000'000);
    CHECK(user::native::device_poll_deadline(idle_now + 1) == idle_now + 1);
    check_final_flush();
    std::puts("OK_HOST irq_wait_time model=pass");
    return 0;
}
