#pragma once

#include "ok/abi/linux_user.hpp"
#include "ok/sched/signal_mask.hpp"

#include <array>
#include <bit>
#include <span>
#include <type_traits>

namespace ok::user::native
{

using SignalMask = sched::SignalMask;

template <abi::linux_user::Profile Profile>
struct SignalMaskCodec
{
    using Abi = abi::linux_user::Codec<Profile>;
    static constexpr bool mips =
        Profile == abi::linux_user::Profile::mips || Profile == abi::linux_user::Profile::mips64;
    static constexpr usize bytes = mips ? 16 : 8;
    static constexpr usize word_bytes = Abi::profile.word_bytes;
    static constexpr u32 stop = mips ? 23 : 19;
    static constexpr i32 block = mips ? 1 : 0, unblock = block + 1, replace = block + 2;

    static constexpr SignalMask sanitize(SignalMask mask)
    {
        if constexpr (!mips)
        {
            mask.words[1] = 0;
        }
        mask.set(9, false);
        mask.set(stop, false);
        return mask;
    }

    using Word = std::conditional_t<word_bytes == 8, u64, u32>;

    static constexpr Word wire_order(Word value)
    {
        return Abi::profile.big_endian == (std::endian::native == std::endian::big) ? value : std::byteswap(value);
    }

    static constexpr SignalMask decode(const std::array<std::byte, bytes>& input)
    {
        SignalMask mask;
        const auto words = std::bit_cast<std::array<Word, bytes / word_bytes>>(input);
        for (usize i = 0; i < words.size(); ++i)
        {
            // Even on big-endian ILP32, the first word holds signals 1..32.
            mask.words[i * word_bytes / 8] |= u64{wire_order(words[i])} << (i * word_bytes * 8 % 64);
        }
        return mask;
    }

    static constexpr std::array<std::byte, bytes> encode(SignalMask mask)
    {
        std::array<Word, bytes / word_bytes> words{};
        for (usize i = 0; i < words.size(); ++i)
        {
            words[i] = wire_order(static_cast<Word>(mask.words[i * word_bytes / 8] >> (i * word_bytes * 8 % 64)));
        }
        return std::bit_cast<std::array<std::byte, bytes>>(words);
    }
};

// Copy policies bind statically to the checked native user-copy boundary.
template <abi::linux_user::Profile Profile, typename Read, typename Write>
i64 update_signal_mask(SignalMask& current, i32 how, u64 input, u64 output, u64 size, Read&& read, Write&& write)
{
    using Codec = SignalMaskCodec<Profile>;
    if (size != Codec::bytes)
    {
        return -22;
    }
    const auto old = current;
    if (input)
    {
        std::array<std::byte, Codec::bytes> bytes{};
        if (!read(input, std::span<std::byte>{bytes}))
        {
            return -14;
        }
        const auto requested = Codec::sanitize(Codec::decode(bytes));
        if (how != Codec::block && how != Codec::unblock && how != Codec::replace)
        {
            return -22;
        }
        for (usize i = 0; i < current.words.size(); ++i)
        {
            current.words[i] = how == Codec::block     ? current.words[i] | requested.words[i]
                               : how == Codec::unblock ? current.words[i] & ~requested.words[i]
                                                       : requested.words[i];
        }
        current = Codec::sanitize(current);
    }
    if (output)
    {
        const auto bytes = Codec::encode(old);
        if (!write(output, std::span<const std::byte>{bytes}))
        {
            return -14;
        }
    }
    return 0;
}

} // namespace ok::user::native
