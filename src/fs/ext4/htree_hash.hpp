#pragma once

// Private ext4 htree directory hashes: legacy, half-MD4 and TEA, each in the
// signed-char and unsigned-char variants selected by the superblock flags.
// Pure functions; results match the on-disk dx_entry keys (low bit clear).

#include "ok/core/types.hpp"

#include <array>
#include <string_view>

namespace ok::fs::ext4_detail
{

enum class DxHash : u8
{
    legacy = 0,
    half_md4 = 1,
    tea = 2,
    legacy_unsigned = 3,
    half_md4_unsigned = 4,
    tea_unsigned = 5,
};

struct DxHashValue
{
    u32 major{};
    u32 minor{};
};

namespace hash_detail
{
[[nodiscard]] constexpr u32 rol(u32 value, u32 shift)
{
    return (value << shift) | (value >> (32 - shift));
}

[[nodiscard]] constexpr i32 char_value(char value, bool unsigned_chars)
{
    return unsigned_chars ? static_cast<i32>(static_cast<unsigned char>(value))
                          : static_cast<i32>(static_cast<signed char>(value));
}

[[nodiscard]] constexpr u32 legacy(std::string_view name, bool unsigned_chars)
{
    u32 hash0 = 0x12a3fe2d, hash1 = 0x37abe8f9;
    for (const char c : name)
    {
        u32 hash = hash1 + (hash0 ^ static_cast<u32>(char_value(c, unsigned_chars) * 7152373));
        if (hash & 0x80000000u)
        {
            hash -= 0x7fffffff;
        }
        hash1 = hash0;
        hash0 = hash;
    }
    return hash0 << 1;
}

// Packs up to num*4 name bytes into words, padding with the length pattern.
constexpr void pack(std::string_view name, usize length, std::array<u32, 8>& out, usize num, bool unsigned_chars)
{
    u32 pad = static_cast<u32>(length) | (static_cast<u32>(length) << 8);
    pad |= pad << 16;
    u32 value = pad;
    usize count = length > num * 4 ? num * 4 : length;
    usize word = 0;
    i32 remaining = static_cast<i32>(num);
    for (usize index = 0; index < count; ++index)
    {
        value = static_cast<u32>(char_value(name[index], unsigned_chars)) + (value << 8);
        if (index % 4 == 3)
        {
            out[word++] = value;
            value = pad;
            --remaining;
        }
    }
    if (--remaining >= 0)
    {
        out[word++] = value;
    }
    while (--remaining >= 0)
    {
        out[word++] = pad;
    }
}

constexpr void half_md4_transform(std::array<u32, 4>& buffer, const std::array<u32, 8>& in)
{
    constexpr u32 k2 = 013240474631u, k3 = 015666365641u;
    u32 a = buffer[0], b = buffer[1], c = buffer[2], d = buffer[3];
    const auto f = [](u32 x, u32 y, u32 z) { return z ^ (x & (y ^ z)); };
    const auto g = [](u32 x, u32 y, u32 z) { return (x & y) + ((x ^ y) & z); };
    const auto h = [](u32 x, u32 y, u32 z) { return x ^ y ^ z; };
    const auto round = [](auto fn, u32& w, u32 x, u32 y, u32 z, u32 input, u32 shift)
    {
        w += fn(x, y, z) + input;
        w = rol(w, shift);
    };
    round(f, a, b, c, d, in[0], 3);
    round(f, d, a, b, c, in[1], 7);
    round(f, c, d, a, b, in[2], 11);
    round(f, b, c, d, a, in[3], 19);
    round(f, a, b, c, d, in[4], 3);
    round(f, d, a, b, c, in[5], 7);
    round(f, c, d, a, b, in[6], 11);
    round(f, b, c, d, a, in[7], 19);
    round(g, a, b, c, d, in[1] + k2, 3);
    round(g, d, a, b, c, in[3] + k2, 5);
    round(g, c, d, a, b, in[5] + k2, 9);
    round(g, b, c, d, a, in[7] + k2, 13);
    round(g, a, b, c, d, in[0] + k2, 3);
    round(g, d, a, b, c, in[2] + k2, 5);
    round(g, c, d, a, b, in[4] + k2, 9);
    round(g, b, c, d, a, in[6] + k2, 13);
    round(h, a, b, c, d, in[3] + k3, 3);
    round(h, d, a, b, c, in[7] + k3, 9);
    round(h, c, d, a, b, in[2] + k3, 11);
    round(h, b, c, d, a, in[6] + k3, 15);
    round(h, a, b, c, d, in[1] + k3, 3);
    round(h, d, a, b, c, in[5] + k3, 9);
    round(h, c, d, a, b, in[0] + k3, 11);
    round(h, b, c, d, a, in[4] + k3, 15);
    buffer[0] += a;
    buffer[1] += b;
    buffer[2] += c;
    buffer[3] += d;
}

constexpr void tea_transform(std::array<u32, 4>& buffer, const std::array<u32, 8>& in)
{
    u32 sum = 0, b0 = buffer[0], b1 = buffer[1];
    const u32 a = in[0], b = in[1], c = in[2], d = in[3];
    for (int round = 0; round < 16; ++round)
    {
        sum += 0x9e3779b9u;
        b0 += ((b1 << 4) + a) ^ (b1 + sum) ^ ((b1 >> 5) + b);
        b1 += ((b0 << 4) + c) ^ (b0 + sum) ^ ((b0 >> 5) + d);
    }
    buffer[0] += b0;
    buffer[1] += b1;
}
} // namespace hash_detail

// `seed` is s_hash_seed; an all-zero seed selects the MD4 initial vector.
[[nodiscard]] constexpr DxHashValue dx_hash(std::string_view name, DxHash version, const std::array<u32, 4>& seed)
{
    std::array<u32, 4> buffer{0x67452301u, 0xefcdab89u, 0x98badcfeu, 0x10325476u};
    if (seed[0] || seed[1] || seed[2] || seed[3])
    {
        buffer = seed;
    }
    DxHashValue value{};
    switch (version)
    {
        case DxHash::legacy:
        case DxHash::legacy_unsigned:
            value.major = hash_detail::legacy(name, version == DxHash::legacy_unsigned);
            break;
        case DxHash::half_md4:
        case DxHash::half_md4_unsigned:
        {
            std::array<u32, 8> in{};
            for (usize at = 0;; at += 32)
            {
                hash_detail::pack(name.substr(at), name.size() - at, in, 8, version == DxHash::half_md4_unsigned);
                hash_detail::half_md4_transform(buffer, in);
                if (name.size() - at <= 32)
                {
                    break;
                }
            }
            value.major = buffer[1];
            value.minor = buffer[2];
            break;
        }
        case DxHash::tea:
        case DxHash::tea_unsigned:
        {
            std::array<u32, 8> in{};
            for (usize at = 0;; at += 16)
            {
                hash_detail::pack(name.substr(at), name.size() - at, in, 4, version == DxHash::tea_unsigned);
                hash_detail::tea_transform(buffer, in);
                if (name.size() - at <= 16)
                {
                    break;
                }
            }
            value.major = buffer[0];
            value.minor = buffer[1];
            break;
        }
    }
    value.major &= ~u32{1};
    if (value.major == (0x7fffffffu << 1))
    {
        value.major = (0x7fffffffu - 1) << 1;
    }
    return value;
}

} // namespace ok::fs::ext4_detail
