#pragma once

#include "ok/abi/linux_user.hpp"
#include "ok/sched/resources.hpp"

#include <optional>

namespace ok::abi::linux_user
{
// RLIMIT_* numbers and struct rlimit of one Linux profile. The numbers 5 to 9
// differ on MIPS (arch/mips/include/uapi/asm/resource.h). prlimit64 has two
// 64-bit words on every profile; getrlimit, ugetrlimit and setrlimit have two
// words of the profile. A 32-bit Linux keeps limits in its word: a wide value
// from 0xffffffff on is unlimited there, and the word calls name unlimited with
// the profile's own number.
template <Profile Selected>
struct ResourceLimitCodec
{
    using Machine = Codec<Selected>;
    static constexpr bool mips = Selected == Profile::mips || Selected == Profile::mips64;
    static constexpr usize word = Machine::profile.word_bytes;
    static constexpr usize wide_bytes = 16;
    static constexpr usize legacy_bytes = 2 * word;
    static constexpr u32 resources = 16;

    // The common number (x86_64) of a profile's resource.
    [[nodiscard]] static constexpr std::optional<u32> common(u64 resource)
    {
        if (resource >= resources)
        {
            return std::nullopt;
        }
        if constexpr (mips)
        {
            // NOFILE, AS, RSS, NPROC, MEMLOCK
            constexpr std::array<u8, 5> numbers{7, 9, 5, 6, 8};
            if (resource >= 5 && resource < 10)
            {
                return numbers[resource - 5];
            }
        }
        return static_cast<u32>(resource);
    }

    enum class Call : u8
    {
        wide,
        word,
        old_word, // getrlimit where the profile also has ugetrlimit: at most 2 GiB
    };

    // RLIM_INFINITY of the profile's word calls.
    static constexpr u64 unlimited = word == 8 ? ~u64{0} : mips ? u64{0x7fffffff} : u64{0xffffffff};

    static constexpr void encode(std::span<u8> bytes, sched::ResourceLimit limit, Call call)
    {
        const usize width = bytes.size() / 2;
        store(bytes.first(width), narrow(limit.current, call));
        store(bytes.subspan(width), narrow(limit.maximum, call));
    }

    [[nodiscard]] static constexpr sched::ResourceLimit decode(std::span<const u8> bytes)
    {
        const usize width = bytes.size() / 2;
        return {widen(load(bytes.first(width)), width), widen(load(bytes.subspan(width)), width)};
    }

private:
    [[nodiscard]] static constexpr u64 widen(u64 value, usize width)
    {
        const bool none = value == unlimited || (word == 4 && width == 8 && value >= 0xffffffff);
        return none ? ~u64{0} : value;
    }

    [[nodiscard]] static constexpr u64 narrow(u64 value, Call call)
    {
        if (call == Call::wide || word == 8)
        {
            return value;
        }
        const u64 fitting = value > 0xffffffff ? unlimited : value;
        return call == Call::old_word && fitting > 0x7fffffff ? 0x7fffffff : fitting;
    }

    static constexpr void store(std::span<u8> bytes, u64 value)
    {
        for (usize index = 0; index < bytes.size(); ++index)
        {
            const usize at = Machine::profile.big_endian ? bytes.size() - 1 - index : index;
            bytes[at] = static_cast<u8>(value >> (8 * index));
        }
    }

    [[nodiscard]] static constexpr u64 load(std::span<const u8> bytes)
    {
        u64 value{};
        for (usize index = 0; index < bytes.size(); ++index)
        {
            const usize at = Machine::profile.big_endian ? index : bytes.size() - 1 - index;
            value = value << 8 | bytes[at];
        }
        return value;
    }
};
} // namespace ok::abi::linux_user
