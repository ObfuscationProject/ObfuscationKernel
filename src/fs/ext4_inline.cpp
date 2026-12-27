// Durable ext4 profile: inline data (D11, incompat inline_data).
//
// An inline inode (flag 0x10000000) keeps its bytes in i_block (60 bytes)
// followed by the value of the in-inode extended attribute system.data
// (name index 7, "data"). A regular file's bytes are its contents; an inline
// directory starts with the le32 parent inode number, then records in the rest
// of i_block and in the system.data value, without '.' and '..'.
//
// Reads use these bytes directly: a regular file reads them, and an inline
// directory is presented as one synthesized directory block ('.', '..', the
// records) with physical block 0, so lookup, listing and the emptiness check
// share the block-directory code. The first mutation of an inline inode's data
// (write, truncate, a directory insert or removal, a moved directory's '..')
// converts it to an extent inode, as Linux does when inline data no longer
// fits: one block holds the bytes (or the packed directory), system.data
// leaves the in-inode attribute area and the inline flag is cleared.

#include "ext4/checksum.hpp"
#include "ext4/dirent.hpp"
#include "ok/fs/ext4/layout.hpp"

namespace ok::fs
{
namespace
{
using namespace ext4_detail;
constexpr u32 extents_flag = 0x80000;
constexpr u16 extent_magic = 0xf30a;
constexpr u32 attribute_magic = 0xea020000u;
constexpr u8 system_index = 7;
constexpr usize inline_block_bytes = 60;

Status corrupt_inline()
{
    return Status::io_error("invalid ext4 inline data");
}

struct InodeAttribute
{
    usize entry{}; // Offset of the entry in the inode.
    usize size{};  // Entry size, padded to 4.
    usize value{}; // Offset of the value in the inode.
    u32 value_size{};
    u8 index{};
    u8 name_length{};
};

// Walks the in-inode attribute entries; `visit` returns false to stop.
template <typename Visitor>
Status walk_inode_attributes(const std::byte* record, usize inode_size, Visitor&& visit)
{
    if (inode_size <= 128)
    {
        return Status::success();
    }
    const usize base = 128 + le16(record + 128);
    if (base + 4 > inode_size || le32(record + base) != attribute_magic)
    {
        return Status::success();
    }
    const usize first = base + 4;
    usize at = first;
    while (at + 4 <= inode_size && le32(record + at))
    {
        if (at + 16 > inode_size)
        {
            return corrupt_inline();
        }
        InodeAttribute attribute;
        attribute.entry = at;
        attribute.name_length = std::to_integer<u8>(record[at]);
        attribute.index = std::to_integer<u8>(record[at + 1]);
        attribute.value = first + le16(record + at + 2);
        attribute.value_size = le32(record + at + 8);
        attribute.size = (16u + attribute.name_length + 3u) & ~usize{3};
        if (le32(record + at + 4) || at + attribute.size > inode_size
            || attribute.value + attribute.value_size > inode_size)
        {
            return corrupt_inline();
        }
        if (!visit(attribute))
        {
            return Status::success();
        }
        at += attribute.size;
    }
    return Status::success();
}

bool is_system_data(const std::byte* record, const InodeAttribute& attribute)
{
    return attribute.index == system_index && attribute.name_length == 4
           && record[attribute.entry + 16] == std::byte{'d'} && record[attribute.entry + 17] == std::byte{'a'}
           && record[attribute.entry + 18] == std::byte{'t'} && record[attribute.entry + 19] == std::byte{'a'};
}
} // namespace

bool Ext4FileSystem::is_inline(const Inode& record) const
{
    return inline_data_ && (le32(record.data() + 32) & inline_flag) != 0;
}

usize Ext4FileSystem::directory_size(const Inode& directory) const
{
    return is_inline(directory) ? block_size_ : le32(directory.data() + 4);
}

Result<usize> Ext4FileSystem::inline_bytes(const Inode& record, std::span<std::byte> out) const
{
    if (out.size() < inline_block_bytes)
    {
        return Status::invalid_argument("ext4 inline buffer");
    }
    for (usize i = 0; i < inline_block_bytes; ++i)
    {
        out[i] = record[40 + i];
    }
    usize total = inline_block_bytes;
    Status failure{};
    if (auto status = walk_inode_attributes(
            record.data(),
            inode_size_,
            [&](const InodeAttribute& attribute)
            {
                if (!is_system_data(record.data(), attribute))
                {
                    return true;
                }
                if (inline_block_bytes + attribute.value_size > out.size())
                {
                    failure = corrupt_inline();
                    return false;
                }
                for (u32 i = 0; i < attribute.value_size; ++i)
                {
                    out[inline_block_bytes + i] = record[attribute.value + i];
                }
                total += attribute.value_size;
                return false;
            }
        );
        !status)
    {
        return status;
    }
    if (!failure)
    {
        return failure;
    }
    return total;
}

Result<Ext4FileSystem::DirectoryBlock> Ext4FileSystem::inline_directory_block(
    u32 ino,
    const Inode& directory,
    Block& out
) const
{
    std::array<std::byte, 512> bytes{};
    auto total = inline_bytes(directory, bytes);
    if (!total)
    {
        return total.status();
    }
    for (auto& byte : out)
    {
        byte = std::byte{0};
    }
    const usize end = directory_end();
    usize at = 0;
    const auto put = [&](u32 number, std::string_view name, u8 type) -> bool
    {
        const u16 size = dirent_size(name.size());
        if (at + size > end)
        {
            return false;
        }
        put_le32(out.data() + at, number);
        put_le16(out.data() + at + 4, size);
        out[at + 6] = std::byte(name.size());
        out[at + 7] = std::byte(type);
        for (usize i = 0; i < name.size(); ++i)
        {
            out[at + 8 + i] = std::byte(name[i]);
        }
        at += size;
        return true;
    };
    bool fits = put(ino, ".", 2) && put(le32(bytes.data()), "..", 2);
    // Records in i_block after the parent number, then in system.data.
    const auto copy = [&](const std::byte* area, usize length)
    {
        return walk_dirents(
            area,
            length,
            [&](const Dirent& entry)
            {
                if (entry.inode && !put(entry.inode, entry.name, std::to_integer<u8>(area[entry.offset + 7])))
                {
                    fits = false;
                }
                return fits;
            }
        );
    };
    if (!fits || !copy(bytes.data() + 4, inline_block_bytes - 4)
        || (total.value() > inline_block_bytes
            && !copy(bytes.data() + inline_block_bytes, total.value() - inline_block_bytes))
        || !fits)
    {
        return io_status(corrupt_inline());
    }
    // The last record spans the rest of the block.
    usize last = 0;
    for (usize offset = 0; offset < at; offset += le16(out.data() + offset + 4))
    {
        last = offset;
    }
    put_le16(out.data() + last + 4, static_cast<u16>(end - last));
    if (metadata_csum_)
    {
        init_dirent_tail(out.data(), block_size_);
    }
    return DirectoryBlock{0, end, false, false};
}

Status Ext4FileSystem::inline_expand(u32 ino, Inode& record, bool discard)
{
    if (!is_inline(record))
    {
        return Status::success();
    }
    if (failed_)
    {
        return Status::io_error("ext4 I/O failed; further writes disabled");
    }
    if (!writable_)
    {
        return Status::denied("ext4 mounted read-only");
    }
    const auto type = le16(record.data()) & mode_type_mask;
    if (type != mode_regular && type != mode_directory)
    {
        return Status::unsupported("ext4 inline data outside files and directories");
    }
    Block data{};
    bool used = true;
    if (type == mode_directory)
    {
        auto synthesized = inline_directory_block(ino, record, data);
        if (!synthesized)
        {
            return synthesized.status();
        }
    }
    else
    {
        std::array<std::byte, 512> bytes{};
        auto total = inline_bytes(record, bytes);
        if (!total)
        {
            return total.status();
        }
        const usize size = le32(record.data() + 4);
        if (size > total.value() || size > block_size_)
        {
            return io_status(corrupt_inline());
        }
        if (discard)
        {
            // A zero truncate must also work on a full volume.
            put_le32(record.data() + 4, 0);
        }
        used = size && !discard;
        for (usize i = 0; used && i < size; ++i)
        {
            data[i] = bytes[i];
        }
    }

    // system.data leaves the in-inode attribute area; the other entries keep
    // their bytes and hashes, repacked after the magic with their values at
    // the end of the inode.
    struct Kept
    {
        std::array<std::byte, 64> entry{};
        usize entry_size{};
        usize value_from{};
        u32 value_size{};
    };

    std::array<Kept, 8> kept{};
    usize count = 0;
    Status failure{};
    if (auto status = walk_inode_attributes(
            record.data(),
            inode_size_,
            [&](const InodeAttribute& attribute)
            {
                if (is_system_data(record.data(), attribute))
                {
                    return true;
                }
                if (count == kept.size() || attribute.size > kept[0].entry.size())
                {
                    failure = Status::unsupported("ext4 inline inode with many in-inode attributes");
                    return false;
                }
                auto& k = kept[count++];
                for (usize i = 0; i < attribute.size; ++i)
                {
                    k.entry[i] = record[attribute.entry + i];
                }
                k.entry_size = attribute.size;
                k.value_from = attribute.value;
                k.value_size = attribute.value_size;
                return true;
            }
        );
        !status)
    {
        return status;
    }
    if (!failure)
    {
        return failure;
    }
    if (inode_size_ > 128 && le32(record.data() + 128 + le16(record.data() + 128)) == attribute_magic)
    {
        const usize base = 128 + le16(record.data() + 128), first = base + 4;
        Inode rebuilt = record;
        for (usize i = first; i < inode_size_; ++i)
        {
            rebuilt[i] = std::byte{0};
        }
        usize entry_at = first, value_end = inode_size_;
        for (usize i = 0; i < count; ++i)
        {
            const auto& k = kept[i];
            const usize padded = (k.value_size + 3u) & ~usize{3};
            value_end -= padded;
            if (entry_at + k.entry_size + 4 > value_end)
            {
                return io_status(corrupt_inline());
            }
            for (usize j = 0; j < k.entry_size; ++j)
            {
                rebuilt[entry_at + j] = k.entry[j];
            }
            put_le16(rebuilt.data() + entry_at + 2, static_cast<u16>(k.value_size ? value_end - first : 0));
            for (u32 j = 0; j < k.value_size; ++j)
            {
                rebuilt[value_end + j] = record[k.value_from + j];
            }
            entry_at += k.entry_size;
        }
        record = rebuilt;
    }
    // An empty extent tree, then the one block.
    for (usize i = 40; i < 100; ++i)
    {
        record[i] = std::byte{0};
    }
    put_le16(record.data() + 40, extent_magic);
    put_le16(record.data() + 44, 4);
    put_le32(record.data() + 32, (le32(record.data() + 32) & ~inline_flag) | extents_flag);
    if (type == mode_directory)
    {
        put_le32(record.data() + 4, block_size_);
    }
    if (used)
    {
        auto block = allocate(false);
        if (!block)
        {
            return block.status();
        }
        if (auto status = extent_insert(ino, record, 0, block.value()); !status.ok())
        {
            return status;
        }
        if (type == mode_directory)
        {
            if (auto status = write_directory_block(ino, record, block.value(), data); !status)
            {
                return status;
            }
        }
        else if (auto status = write_data_block(block.value(), data); !status.ok())
        {
            return status;
        }
    }
    return save_inode(ino, record);
}

} // namespace ok::fs
