#pragma once

#include "../boot/fdt_rtc.hpp"

namespace ok::arch
{

// The supervisor mapping installed by ppc/boot.S.
inline constexpr u64 ccsr_physical = 0xfe0000000ull;
inline constexpr u64 ccsr_bytes = 0x100000;
inline constexpr uptr ccsr_virtual = 0xe0000000u;

inline bool in_ccsr(u64 physical, u64 bytes)
{
    return bytes <= ccsr_bytes && physical >= ccsr_physical && physical - ccsr_physical <= ccsr_bytes - bytes;
}

inline Result<uptr> rtc_registers(std::span<const std::byte> blob, boot::FdtRtc device)
{
    auto physical = boot::parse_fdt_rtc(blob, device);
    if (!physical)
    {
        return physical.status();
    }
    const auto [address, size] = physical.value();
    if (device == boot::FdtRtc::ds1338)
    {
        if (!in_ccsr(address, size))
        {
            return Status::unsupported("MPC I2C outside mapped CCSR");
        }
        return ccsr_virtual + static_cast<uptr>(address - ccsr_physical);
    }
    // Keep the TOY enable write in virt's identity-mapped I/O hole.
    if ((address & 3) || address < 0x10000000 || address >= 0x80000000 || size > 0x80000000 - address)
    {
        return Status::unsupported("LS7A outside aligned virt MMIO");
    }
    return static_cast<uptr>(address);
}

void install_fdt_clock(uptr base) noexcept;

} // namespace ok::arch
