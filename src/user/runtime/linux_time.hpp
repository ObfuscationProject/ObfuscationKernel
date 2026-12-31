#pragma once

#include "ok/abi/linux_native.hpp"
#include "ok/time/public_clock.hpp"
#include "ok/user/uaccess.hpp"

namespace ok::user::native::legacy_time
{
namespace lu = abi::linux_user;

template <lu::Profile P>
constexpr bool matches(u64 number)
{
    if constexpr (P == lu::Profile::x86_64)
    {
        return number == 201;
    }
    if constexpr (P == lu::Profile::i386 || P == lu::Profile::ppc || P == lu::Profile::mips)
    {
        return number == (P == lu::Profile::mips ? 4013 : 13);
    }
    return false;
}

template <lu::Profile P>
i64 result(const arch::execution::AddressSpace& space, uptr destination, time::EpochTime now)
{
    // The native syscall always stores eight bytes. Linux time stores one target long.
    constexpr auto width = lu::Codec<P>::profile.word_bytes;
    auto seconds = time::native_time_seconds<width>(now);
    if (!seconds)
    {
        return -75;
    }
    if (destination)
    {
        using Word = std::conditional_t<width == 4, u32, u64>;
        auto value = static_cast<Word>(seconds.value());
        if constexpr (lu::Codec<P>::profile.big_endian != (std::endian::native == std::endian::big))
        {
            value = std::byteswap(value);
        }
        if (!uaccess::copy_to_user(space, destination, &value, sizeof(value)))
        {
            return -14;
        }
    }
    return seconds.value();
}
} // namespace ok::user::native::legacy_time
