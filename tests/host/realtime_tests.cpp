#include "ok/time/epoch.hpp"
#include "ok/time/rtc.hpp"

#include <array>
#include <cassert>
#include <cstdio>
#include <limits>

using namespace ok;
using namespace ok::time;

namespace
{
struct Bus
{
    std::array<u32, 1024> words{};
    std::array<u32, 1024> trace{};
    usize count{};
    bool tear{}, stop{}, goldfish{};
    u64 goldfish_value{};
    u32 latched{};

    u32 read(u32 offset)
    {
        assert(offset % 4 == 0 && offset < 4096 && count < trace.size());
        trace[count++] = offset;
        if (goldfish && offset == 0)
        {
            latched = static_cast<u32>(goldfish_value >> 32);
            return static_cast<u32>(goldfish_value++);
        }
        if (goldfish && offset == 4)
        {
            return latched;
        }
        if (tear && offset == 0x2c)
        {
            return (words[offset / 4] += 16);
        }
        if (stop && count > 9 && offset == 0x0c)
        {
            return 0;
        }
        return words[offset / 4];
    }
};

Bus pl031()
{
    Bus bus{};
    constexpr u32 id[]{0x31, 0x10, 0x14, 0, 0x0d, 0xf0, 5, 0xb1};
    for (u32 i = 0; i < 8; ++i)
    {
        bus.words[(0xfe0 + 4 * i) / 4] = id[i];
    }
    bus.words[3] = 1;
    return bus;
}

void registers()
{
    auto arm = pl031();
    arm.words[0] = 0xffffffff;
    auto value = read_pl031(arm);
    assert(value && value.value().time == (EpochTime{4294967295, 0}));
    assert(value.value().resolution_ns == 1000000000 && value.value().source == EpochSource::pl031);
    arm = pl031();
    arm.words[0] = 0;
    assert(read_pl031(arm).value().time == EpochTime{});
    arm = pl031();
    arm.words[3] = 0;
    assert(read_pl031(arm).status().code() == StatusCode::io_error);
    arm = pl031();
    arm.words[0xfe8 / 4] = 0x80;
    assert(read_pl031(arm).status().code() == StatusCode::unsupported);
    arm = pl031();
    arm.stop = true;
    assert(read_pl031(arm).status().code() == StatusCode::io_error);

    for (u64 raw : {u64{0}, u64{999999999}, u64{1000000000}, u64{0xffffffff}, ~u64{0}})
    {
        Bus fish{};
        fish.goldfish = true;
        fish.goldfish_value = raw;
        fish.latched = 0xbad;
        value = read_goldfish(fish);
        assert(value && value.value().time.seconds == static_cast<i64>(raw / 1000000000));
        assert(value.value().time.nanoseconds == raw % 1000000000);
        assert(fish.count == 2 && fish.trace[0] == 0 && fish.trace[1] == 4);
    }

    Bus loong{};
    assert(read_ls7a(loong).status().code() == StatusCode::unsupported);
    loong = {};
    loong.words[0x40 / 4] = (1 << 11) | (1 << 8);
    loong.words[0x30 / 4] = 124;
    loong.words[0x2c / 4] = (2u << 26) | (29u << 21) | (12u << 16) | (34u << 10) | (56u << 4) | 15;
    value = read_ls7a(loong);
    assert(value && value.value().time == (EpochTime{1709210096, 0}));
    loong.count = 0;
    loong.words[0x30 / 4] = 200;
    assert(read_ls7a(loong).status().code() == StatusCode::invalid_argument); // 2100 is not leap.
    loong.count = 0;
    loong.words[0x30 / 4] = 0xffffffff;
    assert(read_ls7a(loong).status().code() == StatusCode::overflow);
    loong.count = 0;
    loong.words[0x30 / 4] = 124;
    loong.tear = true;
    assert(read_ls7a(loong).status().code() == StatusCode::io_error && loong.count == 257);
}

// An MC146818 behind its index pair: a calendar shown in one of the four
// register formats, one tick to the next second at a chosen access, and UIP
// for the accesses before it.
struct Cmos
{
    Calendar now{}, next{};
    bool binary{}, hours_24{true};
    u32 century{0x32};
    u32 a{0x26}, b{}, d{0x80};
    u32 tick_at{~u32{0}}, uip_accesses{}, count{};
    bool stuck{}, spin{};
    u32 patched_index{~u32{0}}, patched_value{};

    u32 shown(u32 value) const
    {
        return binary ? value : (value / 10) << 4 | value % 10;
    }

    u32 read(u32 index)
    {
        const u32 access = count++;
        assert(index < 0x80);
        if (access == tick_at)
        {
            now = next;
        }
        if (index == patched_index)
        {
            return patched_value;
        }
        switch (index)
        {
            case 0x00:
                return shown(spin ? access % 60 : now.second);
            case 0x02:
                return shown(now.minute);
            case 0x04:
                if (hours_24)
                {
                    return shown(now.hour);
                }
                return shown(now.hour % 12 ? now.hour % 12 : 12) | (now.hour >= 12 ? 0x80 : 0);
            case 0x07:
                return shown(now.day);
            case 0x08:
                return shown(now.month);
            case 0x09:
                return shown(now.year % 100);
            case 0x0a:
                return a | (stuck || (access < tick_at && tick_at - access <= uip_accesses) ? 0x80 : 0);
            case 0x0b:
                return b | (binary ? 4 : 0) | (hours_24 ? 2 : 0);
            case 0x0d:
                return d;
        }
        if (index == century)
        {
            return shown(now.year / 100);
        }
        assert(false);
        return 0;
    }
};

void cmos_vector(Calendar calendar, i64 expected)
{
    for (unsigned form = 0; form < 4; ++form)
    {
        Cmos cmos{.now = calendar, .binary = (form & 1) != 0, .hours_24 = (form & 2) != 0};
        auto named = read_mc146818(cmos, 0x32);
        // A century register gives 1970..9999; a year before the epoch or a
        // century below 19 is refused.
        if (expected < 0)
        {
            assert(named.status().code() == StatusCode::invalid_argument);
        }
        else
        {
            assert(
                named && named.value().time == (EpochTime{expected, 0}) && named.value().source == EpochSource::mc146818
                && named.value().resolution_ns == 1000000000
            );
        }
        // Without one, the documented window 1970..2069 and no other year.
        cmos.count = 0;
        cmos.century = ~u32{0};
        auto windowed = read_mc146818(cmos, 0);
        if (calendar.year >= 1970 && calendar.year < 2070)
        {
            assert(windowed && windowed.value().time == (EpochTime{expected, 0}));
        }
        else
        {
            assert(!windowed || windowed.value().time.seconds != expected);
        }
    }
}

void cmos_registers()
{
    const Calendar before{1999, 12, 31, 23, 59, 59}, after{2000, 1, 1, 0, 0, 0};
    constexpr i64 rollover = 946684800;
    // The century turns at every access in turn, with and without a warning
    // from UIP: the reading is one of the two seconds, never a mixture.
    for (unsigned form = 0; form < 4; ++form)
    {
        for (u32 uip : {0u, 1u, 300u})
        {
            for (u32 tick = 0; tick < 64; ++tick)
            {
                for (u32 index : {0x32u, 0u})
                {
                    Cmos cmos{
                        .now = before,
                        .next = after,
                        .binary = (form & 1) != 0,
                        .hours_24 = (form & 2) != 0,
                        .tick_at = tick,
                        .uip_accesses = uip
                    };
                    auto value = read_mc146818(cmos, index);
                    assert(
                        value && (value.value().time.seconds == rollover - 1 || value.value().time.seconds == rollover)
                    );
                }
            }
        }
    }
    const auto refused = [&](auto&& change, StatusCode code, u32 index = 0x32)
    {
        Cmos cmos{.now = after};
        change(cmos);
        assert(read_mc146818(cmos, index).status().code() == code);
        return cmos.count;
    };
    // An absent device floats high, a stopped or dead one says so.
    assert(
        refused(
            [](Cmos& c)
            {
                c.patched_index = 0x0a;
                c.patched_value = 0xff;
            },
            StatusCode::io_error
        )
        == 1
    );
    refused([](Cmos& c) { c.a = 0x66; }, StatusCode::io_error);
    refused([](Cmos& c) { c.d = 0; }, StatusCode::io_error);
    refused([](Cmos& c) { c.b = 0x80; }, StatusCode::io_error);
    refused([](Cmos& c) { c.stuck = true; }, StatusCode::io_error);
    assert(refused([](Cmos& c) { c.spin = true; }, StatusCode::io_error) == 2 + 64 * 2 * 9);
    // A century index that is a clock register or sets the NMI mask is a caller's error.
    for (u32 index : {0x09u, 0x0du, 0x80u, 0x132u})
    {
        assert(refused([](Cmos&) {}, StatusCode::invalid_argument, index) == 0);
    }

    struct Patch
    {
        u32 index, value;
    };

    for (Patch patch :
         {Patch{0x00, 0x60},
          Patch{0x00, 0x0a},
          Patch{0x00, 0xff},
          Patch{0x02, 0x60},
          Patch{0x02, 0xa0},
          Patch{0x04, 0x24},
          Patch{0x04, 0x92},
          Patch{0x07, 0x00},
          Patch{0x07, 0x32},
          Patch{0x07, 0x1a},
          Patch{0x08, 0x00},
          Patch{0x08, 0x13},
          Patch{0x09, 0xa0},
          Patch{0x32, 0x00},
          Patch{0x32, 0x18},
          Patch{0x32, 0x2a},
          Patch{0x32, 0xff}})
    {
        refused(
            [&](Cmos& c)
            {
                c.patched_index = patch.index;
                c.patched_value = patch.value;
            },
            StatusCode::invalid_argument
        );
    }
    for (Patch patch : {Patch{0x04, 0x00}, Patch{0x04, 0x80}, Patch{0x04, 0x13}, Patch{0x04, 0x93}, Patch{0x04, 0x1a}})
    {
        refused(
            [&](Cmos& c)
            {
                c.hours_24 = false;
                c.patched_index = patch.index;
                c.patched_value = patch.value;
            },
            StatusCode::invalid_argument
        );
    }
    for (Patch patch :
         {Patch{0x00, 60},
          Patch{0x04, 24},
          Patch{0x07, 32},
          Patch{0x08, 13},
          Patch{0x09, 100},
          Patch{0x32, 18},
          Patch{0x32, 100}})
    {
        refused(
            [&](Cmos& c)
            {
                c.binary = true;
                c.patched_index = patch.index;
                c.patched_value = patch.value;
            },
            StatusCode::invalid_argument
        );
    }
    // 29 February of the century that is not a leap year, and of the one that is.
    refused([](Cmos& c) { c.now = {2100, 2, 29, 0, 0, 0}; }, StatusCode::invalid_argument);
    Cmos leap{.now = {2000, 2, 29, 0, 0, 0}};
    assert(read_mc146818(leap, 0x32).value().time.seconds == 951782400);
    // 1969 through a named century is a refusal, not 2069.
    refused([](Cmos& c) { c.now = {1969, 12, 31, 23, 59, 59}; }, StatusCode::invalid_argument);
}

void anchors()
{
    const EpochReading origin{{-1, 500000000}, EpochSource::goldfish, 1};
    EpochAnchor absent;
    assert(absent.read({0, 1}).status().code() == StatusCode::not_initialized);
    EpochAnchor ready;
    assert(ready.initialize(origin, {100, 7}, {150, 7}));
    assert(ready.info().acquisition_span_ns == 50 && ready.info().monotonic_generation == 7);
    assert(ready.info().accuracy == Accuracy::unknown);
    assert(ready.read({500000150, 7}).value() == EpochTime{});
    assert(ready.initialize({{123, 0}, EpochSource::pl031, 1}, {0, 1}, {0, 1}));
    assert(ready.read({1500000150, 7}).value() == (EpochTime{1, 0}));
    assert(!ready.read({1500000149, 7}) && ready.info().state == AnchorState::invalidated);
    assert(!ready.initialize(origin, {0, 7}, {0, 7}) && !ready.read({~u64{0}, 7}));
    EpochAnchor generation;
    assert(generation.initialize(origin, {0, 1}, {0, 1}));
    assert(!generation.read({0, 2}) && generation.info().state == AnchorState::invalidated);
    EpochAnchor overflow;
    assert(
        overflow.initialize({{std::numeric_limits<i64>::max(), 999999999}, EpochSource::goldfish, 1}, {0, 1}, {0, 1})
    );
    assert(overflow.read({1, 1}).status().code() == StatusCode::overflow);
    assert(overflow.info().state == AnchorState::invalidated && !overflow.read({0, 1}));
    EpochAnchor unavailable;
    assert(!unavailable.reject(Status::unsupported("fixture missing source")));
    assert(!unavailable.initialize(origin, {0, 1}, {0, 1}));
    assert(unavailable.read({0, 1}).status().code() == StatusCode::unsupported);
    for (auto before : {MonotonicPoint{0, 0}, MonotonicPoint{2, 1}, MonotonicPoint{0, 2}})
    {
        EpochAnchor bad;
        assert(!bad.initialize(origin, before, {1, 1}));
        assert(bad.info().state == AnchorState::unavailable && !bad.read({2, 1}));
    }
    EpochAnchor slow;
    assert(!slow.initialize(origin, {0, 1}, {EpochAnchor::maximum_acquisition_ns + 1, 1}));
    for (EpochReading invalid :
         {EpochReading{},
          EpochReading{{0, 1000000000}, EpochSource::pl031, 1},
          EpochReading{{0, 0}, EpochSource::pl031, 0},
          EpochReading{{0, 0}, static_cast<EpochSource>(255), 1},
          EpochReading{{0, 0}, EpochSource::pl031, 1000000001}})
    {
        EpochAnchor bad;
        assert(!bad.initialize(invalid, {0, 1}, {0, 1}));
    }
    assert(add_elapsed({-1, 999999999}, 1).value() == EpochTime{});
    assert(add_elapsed({std::numeric_limits<i64>::min(), 0}, 0).value().seconds == std::numeric_limits<i64>::min());
    assert(!add_elapsed({0, 1000000000}, 0));
    assert(!add_elapsed({std::numeric_limits<i64>::max(), 0}, 1000000000));
    __extension__ using Wide = __int128;
    u64 random = 42;
    for (unsigned index = 0; index < 10000; ++index)
    {
        random = random * 6364136223846793005ULL + 1;
        const EpochTime base{
            static_cast<i64>(random & 0x7fffffffffffffffULL) - 4000000000000000000LL,
            static_cast<u32>(random % 1000000000)
        };
        const u64 elapsed = random ^ 0x7654321012345678ULL;
        const Wide total = Wide{base.seconds} * 1000000000 + base.nanoseconds + elapsed;
        const Wide seconds = total >= 0 ? total / 1000000000 : (total - 999999999) / 1000000000;
        auto actual = add_elapsed(base, elapsed);
        if (seconds > std::numeric_limits<i64>::max())
        {
            assert(!actual);
        }
        else
        {
            assert(
                actual && actual.value().seconds == seconds
                && actual.value().nanoseconds == total - seconds * 1000000000
            );
        }
    }
}
} // namespace

int main()
{
    registers();
    cmos_registers();
    anchors();
    for (Calendar bad :
         {Calendar{0, 1, 1, 0, 0, 0},
          Calendar{10000, 1, 1, 0, 0, 0},
          Calendar{2024, 0, 1, 0, 0, 0},
          Calendar{2024, 13, 1, 0, 0, 0},
          Calendar{2024, 1, 0, 0, 0, 0},
          Calendar{2024, 4, 31, 0, 0, 0},
          Calendar{2100, 2, 29, 0, 0, 0},
          Calendar{2024, 1, 1, 24, 0, 0},
          Calendar{2024, 1, 1, 0, 60, 0},
          Calendar{2024, 1, 1, 0, 0, 60}})
    {
        assert(!calendar_epoch(bad));
    }
    unsigned year, month, day, hour, minute, second, count = 0;
    long long expected;
    while (std::scanf("%u %u %u %u %u %u %lld", &year, &month, &day, &hour, &minute, &second, &expected) == 7)
    {
        auto actual = calendar_epoch({year, month, day, hour, minute, second});
        assert(actual && actual.value().seconds == expected && actual.value().nanoseconds == 0);
        cmos_vector({year, month, day, hour, minute, second}, expected);
        ++count;
    }
    assert(count > 10000);
    std::printf("REALTIME_MODEL_PASS calendar_oracles=%u scope=hosted-not-hardware\n", count);
}
