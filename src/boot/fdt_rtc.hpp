#pragma once

#include "ok/boot/fdt.hpp"

namespace ok::boot
{

enum class FdtRtc
{
    ls7a,
    ds1338
};

inline constexpr u8 ds1338_address = 0x68;
inline constexpr u32 toy_bytes = 0x44;
inline constexpr u32 mpc_i2c_bytes = 0x11;

// Physical registers of the TOY clock or the DS1338's parent controller.
Result<PhysicalRange> parse_fdt_rtc(std::span<const std::byte> blob, FdtRtc device);

} // namespace ok::boot
