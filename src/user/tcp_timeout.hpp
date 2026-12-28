#pragma once
#include <ok/abi/linux_poll.hpp>
#include <ok/abi/linux_tcp_data.hpp>

namespace ok::user::native
{
template <abi::linux_user::Profile Target>
struct TcpTimeout
{
    using Profile = abi::linux_user::Profile;
    using Codec = abi::linux_user::Codec<Target>;
    static constexpr u32 legacy = Target == Profile::mips || Target == Profile::mips64 ? 0x1005
                                  : Target == Profile::ppc                             ? 19
                                                                                       : 21;
    static constexpr u32 receive_legacy = Target == Profile::mips || Target == Profile::mips64 ? 0x1006
                                          : Target == Profile::ppc                             ? 18
                                                                                               : 20;
    static constexpr u32 receive_time64 = 66;

    static constexpr bool receive(u32 option)
    {
        return option == receive_legacy || option == receive_time64;
    }

    static constexpr u32 time64 = 67;
    static constexpr u64 immediate = ~u64{0};

    static constexpr usize size(u32 level, u32 option)
    {
        if (level != abi::linux_user::tcp_sol_socket[static_cast<usize>(Target)])
        {
            return 0;
        }
        return option == time64 || option == receive_time64   ? 16
               : option == legacy || option == receive_legacy ? 2 * Codec::profile.word_bytes
                                                              : 0;
    }

    static Result<u64> decode(std::span<const std::byte> bytes)
    {
        if (bytes.size() != 8 && bytes.size() != 16)
        {
            return Status::invalid_argument("TCP timeout size");
        }
        const auto width = bytes.size() / 2;
        auto field = [&](usize offset)
        {
            std::array<u8, 8> raw{};
            for (usize i = 0; i < width; ++i)
            {
                raw[i] = std::to_integer<u8>(bytes[offset + i]);
            }
            return abi::linux_user::PollCodec<Target>::word(std::span{raw}.first(width));
        };
        const u64 seconds = field(0), micros = field(width);
        if (micros >= 1000000)
        {
            return Status::invalid_argument("TCP timeout microseconds out of range");
        }
        if (seconds >> (8 * width - 1))
        {
            return immediate;
        }
        // Keep a finite timeout distinct from both zero and the immediate sentinel.
        if (seconds > (immediate - 1 - micros) / 1000000)
        {
            return immediate - 1;
        }
        return seconds * 1000000 + micros;
    }

    static void encode(std::span<std::byte> bytes, u64 micros)
    {
        if (bytes.size() != 8 && bytes.size() != 16)
        {
            return;
        }
        if (micros == immediate)
        {
            micros = 0;
        }
        const auto width = bytes.size() / 2;
        for (usize i = 0; i < width; ++i)
        {
            const usize shift = 8 * (Codec::profile.big_endian ? width - 1 - i : i);
            bytes[i] = std::byte((micros / 1000000) >> shift);
            bytes[width + i] = std::byte((micros % 1000000) >> shift);
        }
    }
};
} // namespace ok::user::native
