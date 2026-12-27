// Report the controls and mapped clocks to scripts/test_platform_power.py.
#include "../../src/arch/platform_rtc.hpp"
#include "fdt_tree.hpp"
#include "ok/boot/fdt.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <vector>

namespace
{
using namespace ok;
using namespace fdt_test;
using Wide = __uint128_t;

struct Window
{
    u64 child, parent, size;
};

struct Bus
{
    u32 addresses, sizes;
    std::vector<Window> ranges;
};

Wide limit(u32 width)
{
    return Wide{1} << (32 * width);
}

// Half-open intervals in a wider type, from the leaf to the root.
std::optional<u64> model(const std::vector<Bus>& buses, Wide start, Wide size)
{
    if (size < boot::toy_bytes)
    {
        return {};
    }
    for (usize i = buses.size(); i-- > 0;)
    {
        const auto& bus = buses[i];
        const Wide end = start + size;
        if (end > limit(bus.addresses))
        {
            return {};
        }
        if (bus.ranges.empty())
        {
            continue;
        }
        std::optional<Wide> mapped;
        for (auto [child, parent, length] : bus.ranges)
        {
            if (child <= start && end <= Wide{child} + length)
            {
                mapped = parent + start - child;
                break;
            }
        }
        if (!mapped)
        {
            return {};
        }
        for (auto [child, parent, length] : bus.ranges)
        {
            const Wide first = std::max(start, Wide{child});
            const Wide last = std::min(end, Wide{child} + length);
            if (first < last
                && (Wide{child} + length > limit(bus.addresses) || Wide{parent} + length > limit(buses[i - 1].addresses)
                    || parent + first - child != *mapped + first - start))
            {
                return {};
            }
        }
        start = *mapped;
    }
    return static_cast<u64>(start);
}

// Power follows the first window containing the address alone.
std::optional<u64> power_model(const std::vector<Bus>& buses, u64 address)
{
    for (usize i = buses.size(); i-- > 0;)
    {
        const auto& ranges = buses[i].ranges;
        if (ranges.empty())
        {
            continue;
        }
        const auto match = std::find_if(
            ranges.begin(),
            ranges.end(),
            [address](Window w) { return w.child <= address && address < Wide{w.child} + w.size; }
        );
        if (match == ranges.end())
        {
            return {};
        }
        address = static_cast<u64>(Wide{match->parent} + address - match->child);
    }
    return address;
}

void append(Bytes& bytes, u64 value, u32 width)
{
    if (width == 2)
    {
        word(bytes, value >> 32);
    }
    word(bytes, static_cast<u32>(value));
}

Bytes clock_tree(const std::vector<Bus>& buses, u64 address, u64 size)
{
    Tree tree;
    tree.root(buses.front().addresses, buses.front().sizes);
    tree.begin("poweroff");
    tree.prop("compatible", string("syscon-poweroff"));
    tree.prop("regmap", cells({1}));
    tree.prop("value", cells({1}));
    tree.end();
    for (usize i = 1; i < buses.size(); ++i)
    {
        const auto& bus = buses[i];
        tree.begin("bus");
        tree.prop("#address-cells", cells({bus.addresses}));
        tree.prop("#size-cells", cells({bus.sizes}));
        Bytes ranges;
        for (auto [child, parent, length] : bus.ranges)
        {
            append(ranges, child, bus.addresses);
            append(ranges, parent, buses[i - 1].addresses);
            append(ranges, length, bus.sizes);
        }
        tree.prop("ranges", ranges);
    }
    tree.begin("rtc");
    tree.prop("phandle", cells({1}));
    tree.prop("compatible", string("loongson,ls7a-rtc"));
    Bytes reg;
    append(reg, address, buses.back().addresses);
    append(reg, size, buses.back().sizes);
    tree.prop("reg", reg);
    tree.end();
    for (usize i = 0; i < buses.size(); ++i)
    {
        tree.end();
    }
    return tree.blob();
}

void random_buses()
{
    constexpr unsigned seed = 0x8211ed8f;
    std::mt19937_64 random(seed);
    const auto width = [&]() -> u32 { return 1 + random() % 2; };
    const auto address = [&](u32 cells, u64 size) -> u64
    {
        const Wide top = limit(cells);
        switch (random() % 5)
        {
            case 0:
                return 0;
            case 1:
                return static_cast<u64>(top - size);
            case 2:
                return static_cast<u64>(top - 1 - random() % size);
            default:
                return static_cast<u64>(random() % top);
        }
    };
    unsigned accepted = 0;
    for (unsigned trial = 0; trial < 10000; ++trial)
    {
        std::vector<Bus> buses(1 + random() % 5);
        for (auto& bus : buses)
        {
            bus.addresses = width();
            bus.sizes = width();
        }
        const u64 size = 1 + random() % 512;
        const u64 start = address(buses.back().addresses, size);
        u64 at = start;
        for (usize i = buses.size() - 1; i > 0; --i)
        {
            auto& bus = buses[i];
            if (random() % 5 == 0)
            {
                continue;
            }
            const u32 above = buses[i - 1].addresses;
            const u64 host = address(above, size);
            // A narrowing identity may leave the next window outside its encoding.
            at = static_cast<u64>(at % limit(bus.addresses));
            const u64 gap = std::min({at, host, random() % 128});
            bus.ranges.push_back({at - gap, host - gap, gap + size + random() % 3});
            const u64 offset = random() % size;
            const u64 child = static_cast<u64>((Wide{at} + offset) % limit(bus.addresses));
            const u64 parent = static_cast<u64>((Wide{host} + offset) % limit(above));
            if (random() % 2)
            {
                bus.ranges.push_back({child, random() % 2 ? parent : address(above, size), random() % (size + 1)});
            }
            if (random() % 2)
            {
                const u64 length = static_cast<u64>(random() % limit(bus.sizes));
                bus.ranges.push_back({address(bus.addresses, size), address(above, size), length});
            }
            std::shuffle(bus.ranges.begin(), bus.ranges.end(), random);
            at = host;
        }
        const auto blob = clock_tree(buses, start, size);
        const auto power = power_model(buses, start);
        boot::FdtPowerMap map{};
        if (boot::parse_fdt_power(blob, map).ok() != power.has_value()
            || (power && (!map.syscon_poweroff.present || map.syscon_poweroff.address != *power)))
        {
            std::fprintf(stderr, "FDT power mismatch seed=%x trial=%u\n", seed, trial);
            std::abort();
        }
        const auto expected = model(buses, start, size);
        const auto actual = boot::parse_fdt_rtc(blob, boot::FdtRtc::ls7a);
        if (expected.has_value() != actual.ok()
            || (expected && (actual.value().address != *expected || actual.value().size != size)))
        {
            std::fprintf(stderr, "FDT translation mismatch seed=%x trial=%u\n", seed, trial);
            std::abort();
        }
        accepted += expected.has_value();
    }
    std::printf("PASS 10000 generated FDT power and RTC translations (%u clocks accepted)\n", accepted);
}
} // namespace

int main(int argc, char** argv)
{
    if (argc == 1)
    {
        random_buses();
        return 0;
    }
    for (int index = 1; index < argc; ++index)
    {
        std::ifstream file(argv[index], std::ios::binary);
        const std::vector<char> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
        ok::boot::FdtPowerMap map{};
        map.guts = 0xdead; // failure must leave the output unchanged
        const auto blob = std::as_bytes(std::span{bytes});
        const auto status = ok::boot::parse_fdt_power(blob, map);
        if (!status)
        {
            std::printf(
                "%s status=%.*s unchanged=%d\n",
                argv[index],
                static_cast<int>(status.message().size()),
                status.message().data(),
                map.guts == 0xdead && !map.syscon_poweroff.present
            );
            continue;
        }
        const auto write = [](const char* name, const ok::boot::FdtRegisterWrite& w)
        {
            if (w.present)
            {
                std::printf(
                    " %s=0x%llx:0x%x:0x%x:%u",
                    name,
                    static_cast<unsigned long long>(w.address),
                    w.value,
                    w.mask,
                    w.width
                );
            }
            else
            {
                std::printf(" %s=none", name);
            }
        };
        std::printf(
            "%s status=ok psci=%s",
            argv[index],
            map.psci == ok::boot::FdtPsciConduit::hvc   ? "hvc"
            : map.psci == ok::boot::FdtPsciConduit::smc ? "smc"
                                                        : "none"
        );
        write("poweroff", map.syscon_poweroff);
        write("reboot", map.syscon_reboot);
        if (map.gpio_poweroff)
        {
            std::printf(
                " gpio=0x%llx:%u:%d",
                static_cast<unsigned long long>(map.gpio_controller),
                map.gpio_pin,
                map.gpio_active_low
            );
        }
        else
        {
            std::printf(" gpio=none");
        }
        if (map.guts_rstcr)
        {
            std::printf(" guts=0x%llx", static_cast<unsigned long long>(map.guts));
        }
        else
        {
            std::printf(" guts=none");
        }
        for (auto device : {ok::boot::FdtRtc::ls7a, ok::boot::FdtRtc::ds1338})
        {
            if (auto base = ok::arch::rtc_registers(blob, device))
            {
                std::printf(
                    " %s=0x%llx",
                    device == ok::boot::FdtRtc::ls7a ? "ls7a" : "ds1338",
                    static_cast<unsigned long long>(base.value())
                );
            }
        }
        std::printf("\n");
    }
    return 0;
}
