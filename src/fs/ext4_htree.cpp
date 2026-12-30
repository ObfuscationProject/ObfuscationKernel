// Durable ext4 profile: directory block checksums and htree (dir_index)
// directories.
//
// A directory becomes an htree when its single block is full, as on Linux:
// block 0 turns into the dx root ('.', '..', dx_root_info, entries) and the
// records move to hash-ordered leaves. Insertion hashes the name, descends
// the index levels (one node level, two with largedir), and splits a full
// leaf by hash, setting the collision bit when equal hashes straddle the
// split. A full root gains a node level; a full node splits into its parent
// while the parent has room; with largedir a full root over one node level
// gains a second node level. Leaves stay unsorted.

#include "ext4/checksum.hpp"
#include "ext4/dirent.hpp"
#include "ext4/htree_hash.hpp"
#include "ok/fs/ext4/layout.hpp"

namespace ok::fs
{
namespace
{
using namespace ext4_detail;
constexpr u32 index_flag = 0x1000;
constexpr usize root_count_offset = 32, node_count_offset = 8;

Status corrupt_htree()
{
    return Status::io_error("invalid ext4 htree directory");
}

bool is_dx_root(const std::byte* block, usize block_size)
{
    return le16(block + 4) == 12 && block[6] == std::byte{1} && block[8] == std::byte{'.'}
           && le16(block + 16) == block_size - 12 && block[18] == std::byte{2} && le32(block + 24) == 0
           && block[29] == std::byte{8};
}

bool valid_index(const std::byte* block, usize base, usize limit, u32 blocks)
{
    const u16 count = le16(block + base + 2);
    if (le16(block + base) != limit || !count || count > limit)
    {
        return false;
    }
    u32 previous = 0;
    for (usize i = 0; i < count; ++i)
    {
        const auto* entry = block + base + i * 8;
        const u32 key = i ? le32(entry) : 0;
        const u32 logical = le32(entry + 4);
        if (!logical || logical >= blocks || key < previous || (i && key == previous && !(key & 1)))
        {
            return false;
        }
        previous = key;
    }
    return true;
}

u8 directory_type(NodeType type)
{
    return type == NodeType::directory ? 2
           : type == NodeType::symlink ? 7
           : type == NodeType::socket  ? 6
           : type == NodeType::fifo    ? 5
                                       : 1;
}

struct Record
{
    u32 hash{};
    u16 offset{}; // In the source block; `fresh` marks the inserted name.
};

constexpr u16 fresh = 0xffff;
constexpr usize record_capacity = 4096 / 12 + 2;

// One frame of the index path: where its entries start and which one was taken.
struct Frame
{
    u32 logical{};
    u32 physical{};
    usize base{};
    usize index{};
    u16 count{};
    u16 limit{};
};

u32 frame_key(const std::byte* block, const Frame& frame, usize index)
{
    return index ? le32(block + frame.base + index * 8) : 0;
}

u32 frame_block(const std::byte* block, const Frame& frame, usize index)
{
    return le32(block + frame.base + index * 8 + 4);
}

void frame_insert(std::byte* block, Frame& frame, usize position, u32 key, u32 logical)
{
    for (usize i = frame.count; i > position; --i)
    {
        for (usize j = 0; j < 8; ++j)
        {
            block[frame.base + i * 8 + j] = block[frame.base + (i - 1) * 8 + j];
        }
    }
    put_le32(block + frame.base + position * 8, key);
    put_le32(block + frame.base + position * 8 + 4, logical);
    ++frame.count;
    put_le16(block + frame.base + 2, frame.count);
}
} // namespace

void Ext4FileSystem::seal_directory_block(u32 ino, const Inode& owner, Block& block) const
{
    if (!metadata_csum_)
    {
        return;
    }
    const u32 seed = inode_seed_of(ino, owner);
    const bool indexed = (le32(owner.data() + 32) & index_flag) != 0;
    const auto seal_dx = [&](usize count_offset)
    {
        const u16 limit = le16(block.data() + count_offset), count = le16(block.data() + count_offset + 2);
        auto* tail = block.data() + count_offset + usize{limit} * 8;
        put_le32(tail, 0);
        put_le32(tail + 4, dx_checksum(seed, block.data(), count_offset, count, tail));
    };
    if (indexed && is_dx_root(block.data(), block_size_))
    {
        seal_dx(root_count_offset);
    }
    else if (indexed && spanning_empty(block.data(), block_size_))
    {
        seal_dx(node_count_offset);
    }
    else
    {
        init_dirent_tail(block.data(), block_size_);
        put_le32(block.data() + block_size_ - 4, dirent_block_checksum(seed, block.data(), block_size_));
    }
}

Status Ext4FileSystem::write_directory_block(u32 ino, const Inode& owner, u32 physical, Block& block)
{
    seal_directory_block(ino, owner, block);
    return write_block(physical, block);
}

Status Ext4FileSystem::verify_directory_block(u32 ino, const Inode& owner, u32 logical, const Block& block) const
{
    const bool indexed = (le32(owner.data() + 32) & index_flag) != 0;
    const usize extra = metadata_csum_ ? 8 : 0;
    const auto check_dx = [&](usize count_offset, usize limit) -> Status
    {
        const u16 count = le16(block.data() + count_offset + 2);
        if (!valid_index(block.data(), count_offset, limit, le32(owner.data() + 4) / block_size_))
        {
            return io_status(corrupt_htree());
        }
        if (!metadata_csum_)
        {
            return Status::success();
        }
        const auto* tail = block.data() + count_offset + limit * 8;
        if (dx_checksum(inode_seed_of(ino, owner), block.data(), count_offset, count, tail) != le32(tail + 4))
        {
            return Status::io_error("ext4 htree index checksum mismatch");
        }
        return Status::success();
    };
    if (indexed && !logical)
    {
        if (!is_dx_root(block.data(), block_size_) || std::to_integer<u8>(block[30]) > (largedir_ ? 2 : 1))
        {
            return io_status(corrupt_htree());
        }
        if (std::to_integer<u8>(block[28]) > 2)
        {
            return Status::unsupported("ext4 htree root layout");
        }
        return check_dx(root_count_offset, (block_size_ - 32 - extra) / 8);
    }
    if (indexed && spanning_empty(block.data(), block_size_))
    {
        // Without checksums an empty leaf has the same shape as a node; the
        // index path, not this check, tells them apart.
        if (!metadata_csum_)
        {
            return Status::success();
        }
        return check_dx(node_count_offset, (block_size_ - 8 - extra) / 8);
    }
    if (!metadata_csum_)
    {
        return Status::success();
    }
    if (!dirent_tail_present(block.data(), block_size_)
        || dirent_block_checksum(inode_seed_of(ino, owner), block.data(), block_size_)
               != le32(block.data() + block_size_ - 4))
    {
        return Status::io_error("ext4 directory block checksum mismatch");
    }
    return Status::success();
}

Result<u32> Ext4FileSystem::htree_leaf(u32 ino, const Inode& directory, std::string_view name, u32* next_hash) const
{
    Block root{};
    auto info = directory_block(ino, directory, 0, root);
    if (!info)
    {
        return info.status();
    }
    u8 version = std::to_integer<u8>(root[28]);
    if (unsigned_hash_)
    {
        version = static_cast<u8>(version + 3);
    }
    const u32 hash = dx_hash(name, static_cast<DxHash>(version), hash_seed_).major;
    const u32 target = next_hash && *next_hash ? *next_hash : hash;
    const u32 blocks = le32(directory.data() + 4) / block_size_;
    u32 following = 0;
    const auto descend = [&](const Block& block, usize base) -> Result<u32>
    {
        const u16 count = le16(block.data() + base + 2);
        usize index = 0;
        while (index + 1 < count && le32(block.data() + base + (index + 1) * 8) <= target)
        {
            ++index;
        }
        if (index + 1 < count)
        {
            following = le32(block.data() + base + (index + 1) * 8);
        }
        const u32 logical = le32(block.data() + base + index * 8 + 4);
        if (!logical || logical >= blocks)
        {
            return io_status(corrupt_htree());
        }
        return logical;
    };
    auto logical = descend(root, root_count_offset);
    if (!logical)
    {
        return logical.status();
    }
    for (u8 level = 0; level < std::to_integer<u8>(root[30]); ++level)
    {
        Block node{};
        auto node_info = directory_block(ino, directory, logical.value(), node);
        if (!node_info)
        {
            return node_info.status();
        }
        if (!node_info.value().skip
            || (!metadata_csum_ && !valid_index(node.data(), node_count_offset, (block_size_ - 8) / 8, blocks)))
        {
            return io_status(corrupt_htree());
        }
        logical = descend(node, node_count_offset);
        if (!logical)
        {
            return logical.status();
        }
    }
    if (next_hash)
    {
        *next_hash = (following & ~u32{1}) == hash ? following : 0;
    }
    return logical.value();
}

namespace
{
// Packs records in order; the last one absorbs the free space before `end`.
template <typename Source>
bool pack_leaf(std::byte* out, usize end, std::span<const Record> records, Source&& source)
{
    for (usize i = 0; i < end; ++i)
    {
        out[i] = std::byte{0};
    }
    usize offset = 0;
    usize previous = end;
    for (const auto& record : records)
    {
        const auto entry = source(record);
        const u16 size = dirent_size(entry.name.size());
        if (offset + size > end)
        {
            return false;
        }
        put_le32(out + offset, entry.inode);
        put_le16(out + offset + 4, size);
        out[offset + 6] = std::byte(entry.name.size());
        out[offset + 7] = std::byte(entry.type);
        for (usize i = 0; i < entry.name.size(); ++i)
        {
            out[offset + 8 + i] = std::byte(entry.name[i]);
        }
        previous = offset;
        offset += size;
    }
    if (previous == end)
    {
        put_le16(out + 4, static_cast<u16>(end));
    }
    else
    {
        put_le16(out + previous + 4, static_cast<u16>(end - previous));
    }
    return true;
}

void sort_records(std::span<Record> records)
{
    for (usize i = 1; i < records.size(); ++i)
    {
        for (usize j = i; j > 0 && records[j - 1].hash > records[j].hash; --j)
        {
            const auto swap = records[j];
            records[j] = records[j - 1];
            records[j - 1] = swap;
        }
    }
}

// Chooses where the upper half starts: near half the bytes, both sides fit.
usize split_point(std::span<const Record> records, auto&& size_of, usize capacity)
{
    usize total = 0;
    for (const auto& record : records)
    {
        total += size_of(record);
    }
    usize running = 0, split = 1;
    for (usize i = 0; i + 1 < records.size(); ++i)
    {
        running += size_of(records[i]);
        split = i + 1;
        if (running * 2 >= total)
        {
            break;
        }
    }
    // Shift until the lower half fits.
    while (split > 1)
    {
        usize lower = 0;
        for (usize i = 0; i < split; ++i)
        {
            lower += size_of(records[i]);
        }
        if (lower <= capacity)
        {
            break;
        }
        --split;
    }
    return split;
}
} // namespace

Status Ext4FileSystem::htree_create(u32 parent, Inode& directory, std::string_view name, u32 ino, NodeType type)
{
    Block source{};
    auto info = directory_block(parent, directory, 0, source);
    if (!info)
    {
        return info.status();
    }
    const u32 root_physical = info.value().physical;
    u8 version = default_hash_;
    const u8 hash_version = static_cast<u8>(version + (unsigned_hash_ ? 3 : 0));
    std::array<Record, record_capacity> records{};
    usize count = 0;
    u32 dot = 0, dotdot = 0;
    usize position = 0;
    bool malformed = false;
    if (!walk_dirents(
            source.data(),
            info.value().end,
            [&](const Dirent& entry)
            {
                if (position == 0 && entry.name == "." && entry.inode)
                {
                    dot = entry.inode;
                }
                else if (position == 1 && entry.name == ".." && entry.inode)
                {
                    dotdot = entry.inode;
                }
                else if (position < 2)
                {
                    malformed = true;
                }
                else if (entry.inode)
                {
                    if (count + 1 >= records.size())
                    {
                        malformed = true;
                    }
                    else
                    {
                        records[count++] = {
                            dx_hash(entry.name, static_cast<DxHash>(hash_version), hash_seed_).major,
                            static_cast<u16>(entry.offset)
                        };
                    }
                }
                ++position;
                return !malformed;
            }
        )
        || malformed || dot != parent || !dotdot)
    {
        return io_status(corrupt_htree());
    }
    records[count++] = {dx_hash(name, static_cast<DxHash>(hash_version), hash_seed_).major, fresh};
    sort_records({records.data(), count});

    struct View
    {
        u32 inode;
        u8 type;
        std::string_view name;
    };

    const auto view = [&](const Record& record) -> View
    {
        if (record.offset == fresh)
        {
            return {ino, directory_type(type), name};
        }
        const auto* e = source.data() + record.offset;
        return {
            le32(e),
            std::to_integer<u8>(e[7]),
            std::string_view(reinterpret_cast<const char*>(e + 8), std::to_integer<u8>(e[6]))
        };
    };
    const auto size_of = [&](const Record& record) { return usize{dirent_size(view(record).name.size())}; };
    const usize end = directory_end();
    usize total = 0;
    for (usize i = 0; i < count; ++i)
    {
        total += size_of(records[i]);
    }
    const usize split = total <= end ? count : split_point({records.data(), count}, size_of, end);
    const usize leaves = split == count ? 1 : 2;
    std::array<Block, 2> leaf{};
    if (!pack_leaf(leaf[0].data(), end, {records.data(), split}, view)
        || (leaves == 2 && !pack_leaf(leaf[1].data(), end, {records.data() + split, count - split}, view)))
    {
        return Status::no_space("ext4 directory records do not fit two leaves");
    }
    // Mark the directory indexed before sealing so every block uses the
    // indexed layout's checksums.
    put_le32(directory.data() + 32, le32(directory.data() + 32) | index_flag);
    for (usize i = 0; i < leaves; ++i)
    {
        auto allocation = allocate(false);
        if (!allocation)
        {
            return allocation.status();
        }
        if (auto status = extent_insert(parent, directory, static_cast<u32>(1 + i), allocation.value()); !status)
        {
            return status;
        }
        put_le32(directory.data() + 4, static_cast<u32>((2 + i) * block_size_));
        if (auto status = write_directory_block(parent, directory, allocation.value(), leaf[i]); !status)
        {
            return status;
        }
    }
    Block root{};
    put_le32(root.data(), parent);
    put_le16(root.data() + 4, 12);
    root[6] = std::byte{1};
    root[7] = std::byte{2};
    root[8] = std::byte{'.'};
    put_le32(root.data() + 12, dotdot);
    put_le16(root.data() + 16, static_cast<u16>(block_size_ - 12));
    root[18] = std::byte{2};
    root[19] = std::byte{2};
    root[20] = root[21] = std::byte{'.'};
    root[28] = std::byte(version);
    root[29] = std::byte{8};
    const u16 limit = static_cast<u16>((block_size_ - 32 - (metadata_csum_ ? 8 : 0)) / 8);
    put_le16(root.data() + root_count_offset, limit);
    put_le16(root.data() + root_count_offset + 2, static_cast<u16>(leaves));
    put_le32(root.data() + root_count_offset + 4, 1);
    if (leaves == 2)
    {
        const u32 key = records[split].hash | (records[split].hash == records[split - 1].hash ? 1u : 0u);
        put_le32(root.data() + root_count_offset + 8, key);
        put_le32(root.data() + root_count_offset + 12, 2);
    }
    if (auto status = write_directory_block(parent, directory, root_physical, root); !status)
    {
        return status;
    }
    if (type == NodeType::directory)
    {
        put_le16(directory.data() + 26, static_cast<u16>(le16(directory.data() + 26) + 1));
    }
    return save_inode(parent, directory);
}

Status Ext4FileSystem::htree_insert(u32 parent, Inode& directory, std::string_view name, u32 ino, NodeType type)
{
    std::array<Block, 3> index{};
    std::array<Frame, 3> frames{};
    auto root_info = directory_block(parent, directory, 0, index[0]);
    if (!root_info)
    {
        return root_info.status();
    }
    usize levels = std::to_integer<u8>(index[0][30]) + 1;
    if (levels > index.size())
    {
        return io_status(corrupt_htree());
    }
    u8 version = std::to_integer<u8>(index[0][28]);
    if (unsigned_hash_)
    {
        version = static_cast<u8>(version + 3);
    }
    const u32 hash = dx_hash(name, static_cast<DxHash>(version), hash_seed_).major;
    u32 blocks = le32(directory.data() + 4) / block_size_;
    u32 logical = 0;
    for (usize level = 0; level < levels; ++level)
    {
        auto& frame = frames[level];
        auto& block = index[level];
        if (level)
        {
            auto node = directory_block(parent, directory, logical, block);
            if (!node)
            {
                return node.status();
            }
            if (!node.value().skip
                || (!metadata_csum_ && !valid_index(block.data(), node_count_offset, (block_size_ - 8) / 8, blocks)))
            {
                return io_status(corrupt_htree());
            }
            frame.physical = node.value().physical;
        }
        else
        {
            frame.physical = root_info.value().physical;
        }
        frame.logical = logical;
        frame.base = level ? node_count_offset : root_count_offset;
        frame.limit = le16(block.data() + frame.base);
        frame.count = le16(block.data() + frame.base + 2);
        while (frame.index + 1 < frame.count && frame_key(block.data(), frame, frame.index + 1) <= hash)
        {
            ++frame.index;
        }
        logical = frame_block(block.data(), frame, frame.index);
        if (!logical || logical >= blocks)
        {
            return io_status(corrupt_htree());
        }
    }
    Block source{};
    auto leaf_info = directory_block(parent, directory, logical, source);
    if (!leaf_info)
    {
        return leaf_info.status();
    }
    if (leaf_info.value().root || (leaf_info.value().skip && metadata_csum_))
    {
        return io_status(corrupt_htree());
    }
    const u16 needed = dirent_size(name.size());
    const usize end = directory_end();
    const auto finish = [&]() -> Status
    {
        if (type == NodeType::directory)
        {
            put_le16(directory.data() + 26, static_cast<u16>(le16(directory.data() + 26) + 1));
        }
        return save_inode(parent, directory);
    };
    // Room in the leaf: place the record in the first gap.
    {
        bool placed = false;
        Block updated = source;
        if (!walk_dirents(
                source.data(),
                end,
                [&](const Dirent& entry)
                {
                    if (entry.length - entry.used() < needed)
                    {
                        return true;
                    }
                    auto* record = updated.data() + entry.offset;
                    const u16 used = entry.used();
                    if (used)
                    {
                        put_le16(record + 4, used);
                        record += used;
                    }
                    put_le32(record, ino);
                    put_le16(record + 4, static_cast<u16>(entry.length - used));
                    record[6] = std::byte(name.size());
                    record[7] = std::byte(directory_type(type));
                    for (usize i = 0; i < name.size(); ++i)
                    {
                        record[8 + i] = std::byte(name[i]);
                    }
                    placed = true;
                    return false;
                }
            ))
        {
            return io_status(corrupt_htree());
        }
        if (placed)
        {
            if (auto status = write_directory_block(parent, directory, leaf_info.value().physical, updated); !status)
            {
                return status;
            }
            return finish();
        }
    }
    // Split the leaf by hash.
    std::array<Record, record_capacity> records{};
    usize count = 0;
    bool overflow = false;
    if (!walk_dirents(
            source.data(),
            end,
            [&](const Dirent& entry)
            {
                if (!entry.inode)
                {
                    return true;
                }
                if (count + 1 >= records.size())
                {
                    overflow = true;
                    return false;
                }
                records[count++] = {
                    dx_hash(entry.name, static_cast<DxHash>(version), hash_seed_).major,
                    static_cast<u16>(entry.offset)
                };
                return true;
            }
        )
        || overflow || !count)
    {
        return io_status(corrupt_htree());
    }
    records[count++] = {hash, fresh};
    sort_records({records.data(), count});

    struct View
    {
        u32 inode;
        u8 type;
        std::string_view name;
    };

    const auto view = [&](const Record& record) -> View
    {
        if (record.offset == fresh)
        {
            return {ino, directory_type(type), name};
        }
        const auto* e = source.data() + record.offset;
        return {
            le32(e),
            std::to_integer<u8>(e[7]),
            std::string_view(reinterpret_cast<const char*>(e + 8), std::to_integer<u8>(e[6]))
        };
    };
    const auto size_of = [&](const Record& record) { return usize{dirent_size(view(record).name.size())}; };
    const usize split = split_point({records.data(), count}, size_of, end);
    std::array<Block, 2> leaves{};
    if (!pack_leaf(leaves[0].data(), end, {records.data(), split}, view)
        || !pack_leaf(leaves[1].data(), end, {records.data() + split, count - split}, view))
    {
        return Status::no_space("ext4 htree leaf split does not fit");
    }
    const u32 key = records[split].hash | (records[split].hash == records[split - 1].hash ? 1u : 0u);
    const auto grow = [&]() -> Result<std::pair<u32, u32>>
    {
        if (blocks >= 0xffffffffu / block_size_ - 1)
        {
            return Status::no_space("ext4 directory size capacity exceeded");
        }
        auto allocation = allocate(false);
        if (!allocation)
        {
            return allocation.status();
        }
        if (auto status = extent_insert(parent, directory, blocks, allocation.value()); !status)
        {
            return status;
        }
        const u32 grown = blocks++;
        put_le32(directory.data() + 4, blocks * block_size_);
        return std::pair<u32, u32>{grown, allocation.value()};
    };
    auto sibling = grow();
    if (!sibling)
    {
        return sibling.status();
    }
    if (auto status = write_directory_block(parent, directory, leaf_info.value().physical, leaves[0]); !status)
    {
        return status;
    }
    if (auto status = write_directory_block(parent, directory, sibling.value().second, leaves[1]); !status)
    {
        return status;
    }
    // Index the new leaf in the deepest frame, adding a level or splitting a
    // node when that frame is full.
    const usize node_limit = (block_size_ - 8 - (metadata_csum_ ? 8 : 0)) / 8;
    auto& last = frames[levels - 1];
    auto& last_block = index[levels - 1];
    if (last.count < last.limit)
    {
        frame_insert(last_block.data(), last, last.index + 1, key, sibling.value().first);
        if (auto status = write_directory_block(parent, directory, last.physical, last_block); !status)
        {
            return status;
        }
        return finish();
    }
    if (levels == 1)
    {
        // The root's entries move into a new node; the root points at it.
        auto node = grow();
        if (!node)
        {
            return node.status();
        }
        Block block{};
        put_le16(block.data() + 4, static_cast<u16>(block_size_));
        Frame frame{
            node.value().first,
            node.value().second,
            node_count_offset,
            last.index,
            last.count,
            static_cast<u16>(node_limit)
        };
        put_le16(block.data() + node_count_offset, frame.limit);
        put_le16(block.data() + node_count_offset + 2, frame.count);
        put_le32(block.data() + node_count_offset + 4, frame_block(last_block.data(), last, 0));
        for (usize i = 1; i < last.count; ++i)
        {
            put_le32(block.data() + node_count_offset + i * 8, frame_key(last_block.data(), last, i));
            put_le32(block.data() + node_count_offset + i * 8 + 4, frame_block(last_block.data(), last, i));
        }
        frame_insert(block.data(), frame, frame.index + 1, key, sibling.value().first);
        if (auto status = write_directory_block(parent, directory, frame.physical, block); !status)
        {
            return status;
        }
        auto& root = index[0];
        for (usize i = root_count_offset + 4; i < block_size_; ++i)
        {
            root[i] = std::byte{0};
        }
        put_le16(root.data() + root_count_offset, last.limit);
        put_le16(root.data() + root_count_offset + 2, 1);
        put_le32(root.data() + root_count_offset + 4, frame.logical);
        root[30] = std::byte{1};
        if (auto status = write_directory_block(parent, directory, frames[0].physical, root); !status)
        {
            return status;
        }
        return finish();
    }
    // A full node splits into two while its parent has room. With largedir a
    // full root over one node level first gains a second node level: the
    // root's entries move into a new node, which becomes the parent.
    if (frames[levels - 2].count >= frames[levels - 2].limit && levels == 2 && largedir_)
    {
        auto moved = grow();
        if (!moved)
        {
            return moved.status();
        }
        auto& root = index[0];
        auto& old = frames[0];
        Block block{};
        put_le16(block.data() + 4, static_cast<u16>(block_size_));
        Frame frame{
            moved.value().first,
            moved.value().second,
            node_count_offset,
            old.index,
            old.count,
            static_cast<u16>(node_limit)
        };
        put_le16(block.data() + node_count_offset, frame.limit);
        put_le16(block.data() + node_count_offset + 2, frame.count);
        put_le32(block.data() + node_count_offset + 4, frame_block(root.data(), old, 0));
        for (usize i = 1; i < old.count; ++i)
        {
            put_le32(block.data() + node_count_offset + i * 8, frame_key(root.data(), old, i));
            put_le32(block.data() + node_count_offset + i * 8 + 4, frame_block(root.data(), old, i));
        }
        for (usize i = root_count_offset + 4; i < block_size_; ++i)
        {
            root[i] = std::byte{0};
        }
        put_le16(root.data() + root_count_offset, old.limit);
        put_le16(root.data() + root_count_offset + 2, 1);
        put_le32(root.data() + root_count_offset + 4, frame.logical);
        root[30] = std::byte{2};
        // Frames: root (one entry), the new node, the full deep node.
        index[2] = index[1];
        frames[2] = frames[1];
        index[1] = block;
        frames[1] = frame;
        frames[0].count = 1;
        frames[0].index = 0;
        levels = 3;
        if (auto status = write_directory_block(parent, directory, frames[1].physical, index[1]); !status)
        {
            return status;
        }
        if (auto status = write_directory_block(parent, directory, frames[0].physical, root); !status)
        {
            return status;
        }
    }
    auto& deep = frames[levels - 1];
    auto& deep_block = index[levels - 1];
    auto& top = frames[levels - 2];
    auto& top_block = index[levels - 2];
    // Two node levels: a full middle node first splits into the root, and
    // the half holding the deep node becomes its parent.
    if (top.count >= top.limit && levels == 3 && frames[0].count < frames[0].limit)
    {
        auto moved = grow();
        if (!moved)
        {
            return moved.status();
        }
        const usize half = top.count / 2;
        Block upper{};
        put_le16(upper.data() + 4, static_cast<u16>(block_size_));
        Frame upper_frame{
            moved.value().first,
            moved.value().second,
            node_count_offset,
            0,
            static_cast<u16>(top.count - half),
            top.limit
        };
        put_le16(upper.data() + node_count_offset, upper_frame.limit);
        put_le16(upper.data() + node_count_offset + 2, upper_frame.count);
        const u32 separator = frame_key(top_block.data(), top, half);
        put_le32(upper.data() + node_count_offset + 4, frame_block(top_block.data(), top, half));
        for (usize i = half + 1; i < top.count; ++i)
        {
            put_le32(upper.data() + node_count_offset + (i - half) * 8, frame_key(top_block.data(), top, i));
            put_le32(upper.data() + node_count_offset + (i - half) * 8 + 4, frame_block(top_block.data(), top, i));
        }
        for (usize i = half; i < top.count; ++i)
        {
            for (usize j = 0; j < 8; ++j)
            {
                top_block[top.base + i * 8 + j] = std::byte{0};
            }
        }
        top.count = static_cast<u16>(half);
        put_le16(top_block.data() + top.base + 2, top.count);
        frame_insert(index[0].data(), frames[0], frames[0].index + 1, separator, upper_frame.logical);
        if (auto status = write_directory_block(parent, directory, frames[0].physical, index[0]); !status)
        {
            return status;
        }
        if (top.index >= half)
        {
            upper_frame.index = top.index - half;
            if (auto status = write_directory_block(parent, directory, top.physical, top_block); !status)
            {
                return status;
            }
            top = upper_frame;
            top_block = upper;
        }
        else if (auto status = write_directory_block(parent, directory, upper_frame.physical, upper); !status)
        {
            return status;
        }
    }
    if (top.count >= top.limit)
    {
        return Status::no_space("ext4 htree directory index is full");
    }
    auto node = grow();
    if (!node)
    {
        return node.status();
    }
    const usize half = deep.count / 2;
    Block upper{};
    put_le16(upper.data() + 4, static_cast<u16>(block_size_));
    Frame upper_frame{
        node.value().first,
        node.value().second,
        node_count_offset,
        0,
        static_cast<u16>(deep.count - half),
        deep.limit
    };
    put_le16(upper.data() + node_count_offset, upper_frame.limit);
    put_le16(upper.data() + node_count_offset + 2, upper_frame.count);
    const u32 upper_key = frame_key(deep_block.data(), deep, half);
    put_le32(upper.data() + node_count_offset + 4, frame_block(deep_block.data(), deep, half));
    for (usize i = half + 1; i < deep.count; ++i)
    {
        put_le32(upper.data() + node_count_offset + (i - half) * 8, frame_key(deep_block.data(), deep, i));
        put_le32(upper.data() + node_count_offset + (i - half) * 8 + 4, frame_block(deep_block.data(), deep, i));
    }
    for (usize i = half; i < deep.count; ++i)
    {
        for (usize j = 0; j < 8; ++j)
        {
            deep_block[deep.base + i * 8 + j] = std::byte{0};
        }
    }
    const u16 old_count = deep.count;
    deep.count = static_cast<u16>(half);
    put_le16(deep_block.data() + deep.base + 2, deep.count);
    static_cast<void>(old_count);
    if (deep.index + 1 <= half)
    {
        frame_insert(deep_block.data(), deep, deep.index + 1, key, sibling.value().first);
    }
    else
    {
        frame_insert(upper.data(), upper_frame, deep.index + 1 - half, key, sibling.value().first);
    }
    if (auto status = write_directory_block(parent, directory, deep.physical, deep_block); !status)
    {
        return status;
    }
    if (auto status = write_directory_block(parent, directory, upper_frame.physical, upper); !status)
    {
        return status;
    }
    frame_insert(top_block.data(), top, top.index + 1, upper_key, upper_frame.logical);
    if (auto status = write_directory_block(parent, directory, top.physical, top_block); !status)
    {
        return status;
    }
    return finish();
}

} // namespace ok::fs
