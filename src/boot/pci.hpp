#pragma once

#include "ok/boot/acpi.hpp"
#include "ok/boot/fdt.hpp"

namespace ok::boot
{
struct PciRange
{
    u64 bus{}, physical{}, size{};
    bool wide{}, io{};

    constexpr bool contains(u64 address, u64 length) const
    {
        return length && address >= bus && length <= size && address - bus <= size - length;
    }
};

struct PciHost
{
    u64 ecam{}; // Address of first_bus.
    u16 segment{};
    u8 first_bus{}, last_bus{255};
    std::array<PciRange, 6> ranges{};
    usize count{};

    struct Route
    {
        u32 address{}, pin{};
        u16 line{};
        bool edge{};
    };

    u32 address_mask{}, pin_mask{};
    std::array<Route, 32> routes{};
    usize route_count{};
    u64 v2m{};

    const Route* route(u8 bus, u8 slot, u8 function, u8 pin) const
    {
        const u32 id = u32{bus} << 16 | u32{slot} << 11 | u32{function} << 8;
        for (usize i = 0; i < route_count; ++i)
        {
            const auto& item = routes[i];
            if (!((item.address ^ id) & address_mask) && !((item.pin ^ pin) & pin_mask))
            {
                return &item;
            }
        }
        return nullptr;
    }

    constexpr u64 register_address(u8 bus, u8 slot, u8 function, u16 offset) const
    {
        return ecam + (static_cast<u64>(bus - first_bus) << 20) + (u64{slot} << 15) + (u64{function} << 12) + offset;
    }

    constexpr u64 config_size() const
    {
        return (u64{last_bus} + 1 - first_bus) << 20;
    }
};

struct PciHosts
{
    std::array<PciHost, 8> hosts{};
    usize count{};

    const PciHost* find(u16 segment, u8 bus) const
    {
        for (usize i = 0; i < count; ++i)
        {
            const auto& h = hosts[i];
            if (h.segment == segment && bus >= h.first_bus && bus <= h.last_bus)
            {
                return &h;
            }
        }
        return nullptr;
    }
};

Status parse_fdt_pci(std::span<const std::byte> blob, PciHost& output);
Status parse_acpi_mcfg(PhysicalReader reader, u64 rsdp, PciHosts& output);

inline constinit PciHosts pci_hosts{};
} // namespace ok::boot
