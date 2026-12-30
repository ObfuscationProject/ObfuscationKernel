#pragma once

// Private ext4 directory-record walker shared by the writer's translation units.

#include "checksum.hpp"
#include "ok/core/types.hpp"

#include <string_view>

namespace ok::fs::ext4_detail
{

struct Dirent
{
    usize offset{};
    u32 inode{};
    u16 length{};
    u8 name_length{};
    u8 type{};
    std::string_view name{};

    // Bytes this record needs for its own name; 0 for a free record.
    [[nodiscard]] u16 used() const
    {
        return inode ? static_cast<u16>((8 + name_length + 3) & ~usize{3}) : 0;
    }
};

[[nodiscard]] constexpr u16 dirent_size(usize name_length)
{
    return static_cast<u16>((8 + name_length + 3) & ~usize{3});
}

// A block that is one record spanning the whole block with no name: an htree
// index node, or an empty leaf on a volume without directory checksums.
[[nodiscard]] constexpr bool spanning_empty(const std::byte* block, usize block_size)
{
    return le32(block) == 0 && le16(block + 4) == block_size && block[6] == std::byte{0};
}

// Visits records in [0, end). `visit(const Dirent &)` returns false to stop.
// Returns false when a record is malformed.
template <typename Visitor>
[[nodiscard]] bool walk_dirents(const std::byte* block, usize end, Visitor&& visit)
{
    for (usize offset = 0; offset < end;)
    {
        if (end - offset < 8)
        {
            return false;
        }
        const std::byte* entry = block + offset;
        Dirent record{
            offset,
            le32(entry),
            le16(entry + 4),
            std::to_integer<u8>(entry[6]),
            std::to_integer<u8>(entry[7]),
            {}
        };
        if (record.length < 8 || record.length % 4 || record.length > end - offset
            || record.name_length > record.length - 8)
        {
            return false;
        }
        record.name = std::string_view(reinterpret_cast<const char*>(entry + 8), record.name_length);
        if (!visit(record))
        {
            return true;
        }
        offset += record.length;
    }
    return true;
}

// Whether a search of this block may conclude that a name is absent. Deleted
// records may keep their old name. The type byte and odd characters in a name
// hide nothing, and Linux accepts them too.
inline bool valid_directory_records(const std::byte* block, usize end, u32 owner, u32 inodes, bool first)
{
    unsigned dots = first ? 0 : 2;
    bool valid = true;
    return walk_dirents(
               block,
               end,
               [&](const Dirent& entry)
               {
                   if (dots < 2)
                   {
                       valid = dots == 0 ? entry.name == "." && entry.inode == owner
                                         : entry.name == ".." && entry.inode && entry.inode <= inodes
                                               && (owner == 2 ? entry.inode == owner : entry.inode != owner);
                       ++dots;
                   }
                   else if (entry.inode)
                   {
                       valid = entry.inode <= inodes && !entry.name.empty() && entry.name != "." && entry.name != "..";
                   }
                   return valid;
               }
           )
           && valid && dots == 2;
}

} // namespace ok::fs::ext4_detail
