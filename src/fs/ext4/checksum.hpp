#pragma once

// Private ext4 metadata_csum and JBD2 checksum helpers for the durable writer.
// Pure functions over on-disk bytes: no I/O, no allocation, endian-neutral.
// Layouts follow the ext4 and JBD2 on-disk formats (crc32c, Castagnoli, as a
// raw state without the final complement).

#include "../path_metrics.hpp"
#include "ok/core/types.hpp"

#include <array>
#include <cstddef>
#include <span>

namespace ok::fs::ext4_detail
{

consteval std::array<u32, 256> make_crc32c_table()
{
    std::array<u32, 256> table{};
    for (u32 index = 0; index < 256; ++index)
    {
        u32 crc = index;
        for (u32 bit = 0; bit < 8; ++bit)
        {
            crc = (crc >> 1) ^ (0x82f63b78u & (0u - (crc & 1u)));
        }
        table[index] = crc;
    }
    return table;
}

inline constexpr std::array<u32, 256> crc32c_table = make_crc32c_table();

[[nodiscard]] constexpr u32 crc32c(u32 crc, const std::byte* data, usize size)
{
#ifdef OK_HOST_PATH_METRICS
    if (!std::is_constant_evaluated())
    {
        path_metrics.crc_bytes += size;
    }
#endif
    for (usize index = 0; index < size; ++index)
    {
        crc = crc32c_table[(crc ^ std::to_integer<u8>(data[index])) & 0xffu] ^ (crc >> 8);
    }
    return crc;
}

[[nodiscard]] constexpr u32 crc32c(u32 crc, std::span<const std::byte> bytes)
{
    return crc32c(crc, bytes.data(), bytes.size());
}

[[nodiscard]] constexpr u32 crc32c_zeros(u32 crc, usize size)
{
#ifdef OK_HOST_PATH_METRICS
    if (!std::is_constant_evaluated())
    {
        path_metrics.crc_bytes += size;
    }
#endif
    for (usize index = 0; index < size; ++index)
    {
        crc = crc32c_table[crc & 0xffu] ^ (crc >> 8);
    }
    return crc;
}

[[nodiscard]] constexpr u32 crc32c_le32(u32 crc, u32 value)
{
    const std::array<std::byte, 4>
        bytes{std::byte(value), std::byte(value >> 8), std::byte(value >> 16), std::byte(value >> 24)};
    return crc32c(crc, bytes);
}

[[nodiscard]] constexpr u32 crc32c_be32(u32 crc, u32 value)
{
    const std::array<std::byte, 4>
        bytes{std::byte(value >> 24), std::byte(value >> 16), std::byte(value >> 8), std::byte(value)};
    return crc32c(crc, bytes);
}

[[nodiscard]] constexpr u16 le16(const std::byte* p)
{
    return static_cast<u16>(std::to_integer<u16>(p[0]) | (std::to_integer<u16>(p[1]) << 8));
}

[[nodiscard]] constexpr u32 le32(const std::byte* p)
{
    return le16(p) | (static_cast<u32>(le16(p + 2)) << 16);
}

constexpr void put_le16(std::byte* p, u16 value)
{
    p[0] = std::byte(value);
    p[1] = std::byte(value >> 8);
}

constexpr void put_le32(std::byte* p, u32 value)
{
    put_le16(p, static_cast<u16>(value));
    put_le16(p + 2, static_cast<u16>(value >> 16));
}

[[nodiscard]] constexpr u32 be32(const std::byte* p)
{
    return (std::to_integer<u32>(p[0]) << 24) | (std::to_integer<u32>(p[1]) << 16) | (std::to_integer<u32>(p[2]) << 8)
           | std::to_integer<u32>(p[3]);
}

constexpr void put_be32(std::byte* p, u32 value)
{
    p[0] = std::byte(value >> 24);
    p[1] = std::byte(value >> 16);
    p[2] = std::byte(value >> 8);
    p[3] = std::byte(value);
}

[[nodiscard]] constexpr u16 be16(const std::byte* p)
{
    return static_cast<u16>((std::to_integer<u16>(p[0]) << 8) | std::to_integer<u16>(p[1]));
}

constexpr void put_be16(std::byte* p, u16 value)
{
    p[0] = std::byte(value >> 8);
    p[1] = std::byte(value);
}

// ---- ext4 superblock (1024 bytes): s_checksum at 0x3fc over the bytes before it.
inline constexpr usize superblock_checksum_offset = 0x3fc;

[[nodiscard]] constexpr u32 superblock_checksum(const std::byte* super)
{
    return crc32c(~u32{0}, super, superblock_checksum_offset);
}

// The recovery flag and the checksum lie in different sectors, so a power cut
// can keep one half of a flag write. Exactly then does the checksum match the
// other value of the flag. Leaves that version in `super` and returns true.
[[nodiscard]] constexpr bool settle_recovery_flag(std::byte* super)
{
    super[96] ^= std::byte{4};
    if (superblock_checksum(super) == le32(super + superblock_checksum_offset))
    {
        return true;
    }
    super[96] ^= std::byte{4};
    return false;
}

// Filesystem checksum seed: s_checksum_seed with INCOMPAT_CSUM_SEED, else the
// crc32c of the filesystem UUID.
[[nodiscard]] constexpr u32 filesystem_seed(const std::byte* super, bool explicit_seed)
{
    return explicit_seed ? le32(super + 0x270) : crc32c(~u32{0}, super + 0x68, 16);
}

// ---- group descriptor: bg_checksum (le16 at 0x1e) is the low half of
// crc32c(seed, le32 group, descriptor with the checksum field zeroed).
inline constexpr usize descriptor_checksum_offset = 0x1e;

[[nodiscard]] constexpr u16 descriptor_checksum(u32 seed, u32 group, const std::byte* descriptor, usize size)
{
    u32 crc = crc32c_le32(seed, group);
    crc = crc32c(crc, descriptor, descriptor_checksum_offset);
    crc = crc32c_zeros(crc, 2);
    crc = crc32c(crc, descriptor + descriptor_checksum_offset + 2, size - descriptor_checksum_offset - 2);
    return static_cast<u16>(crc & 0xffffu);
}

// ---- uninit_bg (gdt_csum without metadata_csum): bg_checksum is
// crc16(~0, uuid, le32 group, descriptor up to the field, the rest of a
// 64-byte descriptor), with the reflected 0x8005 polynomial of Linux crc16.
[[nodiscard]] constexpr u16 crc16(u16 crc, const std::byte* data, usize size)
{
    for (usize i = 0; i < size; ++i)
    {
        crc ^= std::to_integer<u8>(data[i]);
        for (int bit = 0; bit < 8; ++bit)
        {
            crc = static_cast<u16>(crc & 1u ? (crc >> 1) ^ 0xa001u : crc >> 1);
        }
    }
    return crc;
}

[[nodiscard]] constexpr u16 gdt_checksum(const std::byte* uuid, u32 group, const std::byte* descriptor, usize size)
{
    const std::byte number[4]{std::byte(group), std::byte(group >> 8), std::byte(group >> 16), std::byte(group >> 24)};
    u16 crc = crc16(0xffffu, uuid, 16);
    crc = crc16(crc, number, 4);
    crc = crc16(crc, descriptor, descriptor_checksum_offset);
    if (size > 0x20)
    {
        crc = crc16(crc, descriptor + 0x20, size - 0x20);
    }
    return crc;
}

// ---- bitmaps: crc32c(seed, the bitmap bytes covering one group).
[[nodiscard]] constexpr u32 bitmap_checksum(u32 seed, const std::byte* bitmap, usize bytes)
{
    return crc32c(seed, bitmap, bytes);
}

// ---- inodes: per-inode seed, then the record with both checksum halves zeroed.
inline constexpr usize inode_checksum_lo = 0x7c;
inline constexpr usize inode_checksum_hi = 0x82;

[[nodiscard]] constexpr u32 inode_seed(u32 seed, u32 ino, u32 generation)
{
    return crc32c_le32(crc32c_le32(seed, ino), generation);
}

// Whether the extra inode space holds i_checksum_hi.
[[nodiscard]] constexpr bool inode_has_checksum_hi(const std::byte* inode, usize inode_size)
{
    return inode_size > 128 && le16(inode + 128) >= 4;
}

[[nodiscard]] constexpr u32 inode_checksum(u32 seed, u32 ino, const std::byte* inode, usize inode_size)
{
    u32 crc = inode_seed(seed, ino, le32(inode + 0x64));
    crc = crc32c(crc, inode, inode_checksum_lo);
    crc = crc32c_zeros(crc, 2);
    crc = crc32c(crc, inode + inode_checksum_lo + 2, 128 - inode_checksum_lo - 2);
    if (inode_size > 128)
    {
        crc = crc32c(crc, inode + 128, inode_checksum_hi - 128);
        usize offset = inode_checksum_hi;
        if (inode_has_checksum_hi(inode, inode_size))
        {
            crc = crc32c_zeros(crc, 2);
            offset += 2;
        }
        crc = crc32c(crc, inode + offset, inode_size - offset);
    }
    return crc;
}

[[nodiscard]] constexpr bool all_zero(const std::byte* data, usize size)
{
    for (usize index = 0; index < size; ++index)
    {
        if (data[index] != std::byte{0})
        {
            return false;
        }
    }
    return true;
}

constexpr void seal_inode(u32 seed, u32 ino, std::byte* inode, usize inode_size)
{
    const u32 crc = inode_checksum(seed, ino, inode, inode_size);
    put_le16(inode + inode_checksum_lo, static_cast<u16>(crc));
    if (inode_has_checksum_hi(inode, inode_size))
    {
        put_le16(inode + inode_checksum_hi, static_cast<u16>(crc >> 16));
    }
}

// An all-zero (never used or released) record carries no checksum.
[[nodiscard]] constexpr bool inode_checksum_valid(u32 seed, u32 ino, const std::byte* inode, usize inode_size)
{
    if (all_zero(inode, inode_size))
    {
        return true;
    }
    const u32 crc = inode_checksum(seed, ino, inode, inode_size);
    if (le16(inode + inode_checksum_lo) != static_cast<u16>(crc))
    {
        return false;
    }
    return !inode_has_checksum_hi(inode, inode_size) || le16(inode + inode_checksum_hi) == static_cast<u16>(crc >> 16);
}

// ---- extent tree block: le32 tail after eh_max entries, over the bytes before it.
[[nodiscard]] constexpr usize extent_tail_offset(const std::byte* block)
{
    return 12 + usize{le16(block + 4)} * 12;
}

[[nodiscard]] constexpr u32 extent_block_checksum(u32 inode_seed_value, const std::byte* block)
{
    return crc32c(inode_seed_value, block, extent_tail_offset(block));
}

// ---- directory leaf: a 12-byte fake entry at the block end holds the checksum.
inline constexpr usize dirent_tail_size = 12;

constexpr void init_dirent_tail(std::byte* block, usize block_size)
{
    std::byte* tail = block + block_size - dirent_tail_size;
    put_le32(tail, 0);
    put_le16(tail + 4, dirent_tail_size);
    tail[6] = std::byte{0};
    tail[7] = std::byte{0xde};
    put_le32(tail + 8, 0);
}

[[nodiscard]] constexpr bool dirent_tail_present(const std::byte* block, usize block_size)
{
    const std::byte* tail = block + block_size - dirent_tail_size;
    return le32(tail) == 0 && le16(tail + 4) == dirent_tail_size && tail[6] == std::byte{0}
           && tail[7] == std::byte{0xde};
}

[[nodiscard]] constexpr u32 dirent_block_checksum(u32 inode_seed_value, const std::byte* block, usize block_size)
{
    return crc32c(inode_seed_value, block, block_size - dirent_tail_size);
}

// ---- htree index block: dx_tail {reserved, checksum} after `limit` entries.
// The checksum covers the header and the `count` live entries, then the tail
// reserved word and a zero checksum.
[[nodiscard]] constexpr u32 dx_checksum(
    u32 inode_seed_value,
    const std::byte* block,
    usize count_offset,
    u32 count,
    const std::byte* tail
)
{
    u32 crc = crc32c(inode_seed_value, block, count_offset + usize{count} * 8);
    crc = crc32c(crc, tail, 4);
    return crc32c_zeros(crc, 4);
}

// ---- JBD2: checksum v3 seed and block checksums (big-endian fields).
[[nodiscard]] constexpr u32 jbd2_seed(const std::byte* uuid)
{
    return crc32c(~u32{0}, uuid, 16);
}

inline constexpr usize jbd2_superblock_checksum_offset = 0xfc;

[[nodiscard]] constexpr u32 jbd2_superblock_checksum(const std::byte* super)
{
    u32 crc = crc32c(~u32{0}, super, jbd2_superblock_checksum_offset);
    crc = crc32c_zeros(crc, 4);
    return crc32c(crc, super + jbd2_superblock_checksum_offset + 4, 1024 - jbd2_superblock_checksum_offset - 4);
}

// A block whose checksum field at `offset` reads as zero while hashing.
[[nodiscard]] constexpr u32 jbd2_block_checksum(u32 seed, const std::byte* block, usize size, usize offset)
{
    u32 crc = crc32c(seed, block, offset);
    crc = crc32c_zeros(crc, 4);
    return crc32c(crc, block + offset + 4, size - offset - 4);
}

[[nodiscard]] constexpr u32 jbd2_tag_checksum(u32 seed, u32 sequence, const std::byte* block, usize size)
{
    return crc32c(crc32c_be32(seed, sequence), block, size);
}

} // namespace ok::fs::ext4_detail
