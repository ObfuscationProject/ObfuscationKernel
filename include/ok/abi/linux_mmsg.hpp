#pragma once
#include "ok/abi/linux_profile_data.hpp"

namespace ok::abi::linux_user
{
// Direct calls in musl 1.2.5. O32 and N64 include the syscall base.
struct BatchNumbers
{
    u32 send, receive, time64;

    constexpr bool matches(u64 number) const
    {
        return number && (send == number || receive == number || time64 == number);
    }
};

template <Profile P>
inline constexpr BatchNumbers batch_numbers = std::array<BatchNumbers, 10>{
    {{345, 337, 417},
     {307, 299, 0},
     {269, 243, 0},
     {374, 365, 417},
     {269, 243, 0},
     {269, 0, 417},
     {269, 243, 0},
     {4343, 4335, 4417},
     {5302, 5294, 0},
     {349, 343, 417}}
}[static_cast<usize>(P)];
} // namespace ok::abi::linux_user
