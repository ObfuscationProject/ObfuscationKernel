// Report the controls and mapped clocks to scripts/test_platform_power.py.
#include "../../src/arch/platform_rtc.hpp"
#include "ok/boot/fdt.hpp"

#include <cstdio>
#include <fstream>
#include <iterator>
#include <vector>

int main(int argc, char** argv)
{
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
