#pragma once

#include "ok/arch/types.hpp"

#include <span>

namespace ok::arch
{
template <Architecture A>
inline constexpr uptr direct_offset =
    A == Architecture::i386 ? 0x80000000U
    : A == Architecture::x86_64 || A == Architecture::mips || A == Architecture::mips64
        ? static_cast<uptr>(-2147483648LL)
        : 0;

// The offsets that shared code applies. They are zero in hosted models, which
// use their own storage, and on the profiles that run untranslated or identity
// mapped. They are zero on MIPS too, whose drivers also hand out uncached
// aliases and mask the segment bits themselves.
#if defined(OK_KERNEL_FREESTANDING) && defined(__x86_64__)
inline constexpr uptr ram_base = direct_offset<Architecture::x86_64>;
inline constexpr uptr pc_device_offset = 0xffffffff00000000ULL;
#elif defined(OK_KERNEL_FREESTANDING) && defined(__i386__)
inline constexpr uptr ram_base = direct_offset<Architecture::i386>;
inline constexpr uptr pc_device_offset = 0;
#else
inline constexpr uptr ram_base = 0;
inline constexpr uptr pc_device_offset = 0;
#endif

[[nodiscard]] inline uptr physical_address(const volatile void* pointer)
{
    return reinterpret_cast<uptr>(pointer) - ram_base;
}

template <typename T>
[[nodiscard]] inline T* direct_pointer(uptr physical)
{
    return reinterpret_cast<T*>(ram_base + physical);
}

namespace x86
{
inline constexpr uptr ram_size = 0x40000000;
inline constexpr uptr device_slot = pc_device_offset ? 511 : 3;
inline constexpr uptr kernel_slot = pc_device_offset ? 511 : ram_base >> 30;
inline constexpr uptr firmware_limit = pc_device_offset ? 0xc0000000 : ram_size;

[[nodiscard]] constexpr uptr firmware_address(uptr physical)
{
    return physical < ram_size ? ram_base + physical : pc_device_offset + physical - ram_size;
}

[[nodiscard]] constexpr bool firmware_range(u64 physical, usize size)
{
    // A read cannot straddle the discontinuity between RAM and firmware aliases.
    const auto end = physical < ram_size ? ram_size : firmware_limit;
    return physical && physical < end && size <= end - physical;
}

inline std::span<const std::byte> firmware_window(void*, u64 physical, usize size)
{
    if (!firmware_range(physical, size))
    {
        return {};
    }
    return {reinterpret_cast<const std::byte*>(firmware_address(static_cast<uptr>(physical))), size};
}
} // namespace x86
} // namespace ok::arch
