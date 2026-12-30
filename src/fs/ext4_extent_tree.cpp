// Durable ext4 profile: extent tree growth and truncation.
//
// The root lives in the inode (four entries). A full root moves into a new
// block and the tree grows one level; a full block splits (or, for an append
// at its end, starts a new sibling) and adds an index entry to its parent.
// Index keys always equal the first key of the child, as e2fsck requires.
// Every tree block carries an ext4_extent_tail checksum with metadata_csum.
// Callers save the inode; i_blocks counts data and tree blocks.

#include "ext4/checksum.hpp"
#include "ext4/credits.hpp"
#include "ok/fs/ext4/layout.hpp"

namespace ok::fs
{
namespace
{
using namespace ext4_detail;
constexpr u16 extent_magic = 0xf30a;
constexpr usize max_depth = 3;

Status corrupt_tree()
{
    return Status::io_error("invalid ext4 extent tree");
}

u32 entry_length(const std::byte* entry)
{
    const u16 raw = le16(entry + 4);
    return raw > 32768 ? raw - 32768u : raw;
}

bool extend_previous(std::byte* leaf, u32 logical, u32 physical, usize& position, bool unwritten)
{
    position = 0;
    while (position < le16(leaf + 2) && le32(leaf + 12 + position * 12) <= logical)
    {
        ++position;
    }
    if (!position)
    {
        return false;
    }
    auto* previous = leaf + position * 12;
    const u16 raw = le16(previous + 4);
    const u32 length = entry_length(previous);
    if (!length || (raw > 32768) != unwritten || length >= (unwritten ? 32767u : 32768u) || le16(previous + 6)
        || logical - le32(previous) != length || static_cast<u64>(le32(previous + 8)) + length != physical)
    {
        return false;
    }
    put_le16(previous + 4, static_cast<u16>(raw + 1));
    return true;
}

void insert_at(std::byte* header, usize position, const std::byte* entry)
{
    const u16 entries = le16(header + 2);
    for (usize i = entries; i > position; --i)
    {
        for (usize j = 0; j < 12; ++j)
        {
            header[12 + i * 12 + j] = header[12 + (i - 1) * 12 + j];
        }
    }
    for (usize j = 0; j < 12; ++j)
    {
        header[12 + position * 12 + j] = entry[j];
    }
    put_le16(header + 2, static_cast<u16>(entries + 1));
}

void remove_at(std::byte* header, usize position)
{
    const u16 entries = le16(header + 2);
    for (usize i = position; i + 1 < entries; ++i)
    {
        for (usize j = 0; j < 12; ++j)
        {
            header[12 + i * 12 + j] = header[12 + (i + 1) * 12 + j];
        }
    }
    for (usize j = 0; j < 12; ++j)
    {
        header[12 + (entries - 1) * 12 + j] = std::byte{0};
    }
    put_le16(header + 2, static_cast<u16>(entries - 1));
}
} // namespace

void Ext4FileSystem::seal_extent_block(u32 ino, const Inode& owner, Block& block) const
{
    if (metadata_csum_)
    {
        put_le32(
            block.data() + extent_tail_offset(block.data()),
            extent_block_checksum(inode_seed_of(ino, owner), block.data())
        );
    }
}

Status Ext4FileSystem::extent_insert(u32 ino, Inode& node, u32 logical, u32 physical, bool unwritten)
{
    auto* root = node.data() + 40;
    const auto depth = le16(root + 6);
    if (le16(root) != extent_magic || le16(root + 4) != 4 || le16(root + 2) > 4 || depth > max_depth)
    {
        return Status::unsupported("ext4 extent root layout");
    }
    // A contiguous inline append needs no tree path.
    usize position{};
    if (!depth && extend_previous(root, logical, physical, position, unwritten))
    {
        put_le32(node.data() + 28, le32(node.data() + 28) + block_size_ / 512);
        return Status::success();
    }
    return extent_insert_tree(ino, node, logical, physical, position, unwritten);
}

Status Ext4FileSystem::extent_insert_tree(
    u32 ino,
    Inode& node,
    u32 logical,
    u32 physical,
    usize position,
    bool unwritten
)
{
    auto* root = node.data() + 40;
    const u16 block_max = static_cast<u16>((block_size_ - 12) / 12);
    const u32 sectors = block_size_ / 512;
    usize depth = le16(root + 6);
    // path[k]: the tree block at level k (0 = the inode root) and the entry
    // chosen on the way down.
    std::array<u32, max_depth + 2> blocks{};
    std::array<usize, max_depth + 2> chosen{};
    std::array<Block, max_depth + 2> buffers{};
    const auto header = [&](usize level) -> std::byte* { return level ? buffers[level].data() : root; };
    for (usize level = 0; level < depth; ++level)
    {
        std::byte* h = header(level);
        const u16 entries = le16(h + 2);
        if (!entries)
        {
            return io_status(corrupt_tree());
        }
        usize index = 0;
        while (index + 1 < entries && le32(h + 12 + (index + 1) * 12) <= logical)
        {
            ++index;
        }
        chosen[level] = index;
        const auto* e = h + 12 + index * 12;
        const u32 child = le32(e + 4);
        if (le16(e + 8) || !data_block(child))
        {
            return io_status(corrupt_tree());
        }
        if (auto status = read_block(child, buffers[level + 1]); !status.ok())
        {
            return status;
        }
        const auto* c = buffers[level + 1].data();
        if (le16(c) != extent_magic || le16(c + 4) != block_max || le16(c + 2) > block_max
            || le16(c + 6) != depth - level - 1 || (level + 1 < depth && !le16(c + 2)))
        {
            return io_status(corrupt_tree());
        }
        if (metadata_csum_ && extent_block_checksum(inode_seed_of(ino, node), c) != le32(c + extent_tail_offset(c)))
        {
            return Status::io_error("ext4 extent block checksum mismatch");
        }
        blocks[level + 1] = child;
    }
    const auto write_level = [&](usize level) -> Status
    {
        if (!level)
        {
            return Status::success();
        }
        seal_extent_block(ino, node, buffers[level]);
        return write_block(blocks[level], buffers[level]);
    };
    // A changed first key travels up while it is the first key of its parent.
    const auto propagate = [&](usize level) -> Status
    {
        while (level > 0)
        {
            std::byte* parent = header(level - 1);
            put_le32(parent + 12 + chosen[level - 1] * 12, le32(header(level) + 12));
            if (auto status = write_level(level - 1); !status)
            {
                return status;
            }
            if (chosen[level - 1])
            {
                break;
            }
            --level;
        }
        return Status::success();
    };
    // Leaf: merge with a neighbour or find the insertion position.
    std::byte* leaf = header(depth);
    const u16 entries = le16(leaf + 2);
    if (depth && extend_previous(leaf, logical, physical, position, unwritten))
    {
        put_le32(node.data() + 28, le32(node.data() + 28) + sectors);
        return write_level(depth);
    }
    if (position)
    {
        auto* previous = leaf + 12 + (position - 1) * 12;
        const u32 start = le32(previous), length = entry_length(previous);
        if (logical - start < length)
        {
            return le16(previous + 4) > 32768 ? Status::unsupported("write into an unwritten ext4 extent")
                                              : io_status(corrupt_tree());
        }
    }
    if (position < entries)
    {
        auto* following = leaf + 12 + position * 12;
        if ((le16(following + 4) > 32768) == unwritten && entry_length(following) < (unwritten ? 32767u : 32768u)
            && logical + 1 == le32(following) && physical + 1 == le32(following + 8))
        {
            put_le32(following, logical);
            put_le32(following + 8, physical);
            put_le16(following + 4, static_cast<u16>(le16(following + 4) + 1));
            put_le32(node.data() + 28, le32(node.data() + 28) + sectors);
            if (auto status = write_level(depth); !status)
            {
                return status;
            }
            return position ? Status::success() : propagate(depth);
        }
    }
    std::array<std::byte, 12> entry{};
    put_le32(entry.data(), logical);
    put_le16(entry.data() + 4, unwritten ? 32769 : 1);
    put_le32(entry.data() + 8, physical);
    put_le32(node.data() + 28, le32(node.data() + 28) + sectors);
    usize level = depth;
    for (;;)
    {
        std::byte* h = header(level);
        const u16 count = le16(h + 2), limit = le16(h + 4);
        if (count < limit)
        {
            insert_at(h, position, entry.data());
            if (auto status = write_level(level); !status)
            {
                return status;
            }
            return position || !level ? Status::success() : propagate(level);
        }
        if (!level)
        {
            // Grow: the root's entries move into a new block one level down.
            if (depth == max_depth)
            {
                return Status::overflow("ext4 extent tree depth limit");
            }
            auto allocation = allocate(false);
            if (!allocation)
            {
                return allocation.status();
            }
            put_le32(node.data() + 28, le32(node.data() + 28) + sectors);
            for (usize k = depth + 1; k > 1; --k)
            {
                buffers[k] = buffers[k - 1];
                blocks[k] = blocks[k - 1];
                chosen[k] = chosen[k - 1];
            }
            buffers[1] = {};
            for (usize j = 0; j < 12 + 4 * 12; ++j)
            {
                buffers[1][j] = root[j];
            }
            put_le16(buffers[1].data() + 4, block_max);
            blocks[1] = allocation.value();
            chosen[1] = chosen[0];
            ++depth;
            for (usize j = 12; j < 60; ++j)
            {
                root[j] = std::byte{0};
            }
            put_le16(root + 2, 1);
            put_le16(root + 6, static_cast<u16>(depth));
            put_le32(root + 12, le32(buffers[1].data() + 12));
            put_le32(root + 16, blocks[1]);
            chosen[0] = 0;
            if (auto status = write_level(1); !status)
            {
                return status;
            }
            level = 1;
            continue;
        }
        // Split this block: an append starts an empty sibling, otherwise the
        // upper half moves; then the sibling is indexed in the parent.
        auto allocation = allocate(false);
        if (!allocation)
        {
            return allocation.status();
        }
        put_le32(node.data() + 28, le32(node.data() + 28) + sectors);
        Block sibling{};
        for (usize j = 0; j < 12; ++j)
        {
            sibling[j] = h[j];
        }
        put_le16(sibling.data() + 2, 0);
        const usize half = position == count ? count : count / 2;
        for (usize i = half; i < count; ++i)
        {
            insert_at(sibling.data(), i - half, h + 12 + i * 12);
        }
        for (usize i = count; i > half; --i)
        {
            remove_at(h, i - 1);
        }
        const bool into_sibling = position >= half;
        if (into_sibling)
        {
            insert_at(sibling.data(), position - half, entry.data());
        }
        else
        {
            insert_at(h, position, entry.data());
        }
        seal_extent_block(ino, node, sibling);
        if (auto status = write_block(allocation.value(), sibling); !status)
        {
            return status;
        }
        if (auto status = write_level(level); !status)
        {
            return status;
        }
        if (!into_sibling && !position)
        {
            if (auto status = propagate(level); !status)
            {
                return status;
            }
        }
        entry = {};
        put_le32(entry.data(), le32(sibling.data() + 12));
        put_le32(entry.data() + 4, allocation.value());
        position = chosen[level - 1] + 1;
        --level;
    }
}

// Remove whole blocks in [first, end). Unlike truncate this must not checkpoint
// mid-walk. A full leaf can split once, after the old path has been saved.
Status Ext4FileSystem::extent_punch(u32 ino, Inode& node, u32 first, u32 end, u32 initialize)
{
    auto* root = node.data() + 40;
    const u32 sectors = block_size_ / 512;
    u32 spill{}, physical{}, count{};
    bool spill_unwritten{}, reinsert{};
    // A first write cuts a single block from its reservation. Keep the
    // allocation and order its zeros before publishing the initialized extent.
    if (initialize)
    {
        if (auto status = write_data_block(initialize, Block{}); !status)
        {
            return status;
        }
    }
    auto release = [&](u32 block, u32 length) -> Status
    {
        const auto charged = le32(node.data() + 28);
        if (charged < length * sectors)
        {
            return io_status(corrupt_tree());
        }
        for (u32 n = 0; n < length; ++n)
        {
            if (auto status = free_number(block + n, false); !status)
            {
                return status;
            }
        }
        put_le32(node.data() + 28, charged - length * sectors);
        return {};
    };
    auto visit = [&](auto&& self, std::byte* h, u16 depth, bool& changed) -> Status
    {
        u64 previous{};
        for (usize i = 0; i < le16(h + 2); ++i)
        {
            const auto* e = h + 12 + i * 12;
            const u32 key = le32(e);
            const u32 length = depth ? 1 : entry_length(e);
            if (!length || key < previous || (!depth && (le16(e + 6) || !data_range(le32(e + 8), length))))
            {
                return io_status(corrupt_tree());
            }
            previous = u64{key} + length;
        }
        for (usize i = le16(h + 2); i-- > 0;)
        {
            auto* e = h + 12 + i * 12;
            const u32 key = le32(e);
            if (key >= end)
            {
                continue;
            }
            if (depth)
            {
                const u32 child = le32(e + 4);
                if (le16(e + 8) || !data_block(child))
                {
                    return io_status(corrupt_tree());
                }
                Block buffer{};
                if (auto status = read_block(child, buffer); !status)
                {
                    return status;
                }
                auto* c = buffer.data();
                if (le16(c) != extent_magic || le16(c + 4) != (block_size_ - 12) / 12 || !le16(c + 2)
                    || le16(c + 2) > le16(c + 4) || le16(c + 6) != depth - 1 || le32(c + 12) != key
                    || (metadata_csum_
                        && extent_block_checksum(inode_seed_of(ino, node), c) != le32(c + extent_tail_offset(c))))
                {
                    return io_status(corrupt_tree());
                }
                bool edited{};
                if (auto status = self(self, c, depth - 1, edited); !status)
                {
                    return status;
                }
                if (edited && !le16(c + 2))
                {
                    if (auto status = release(child, 1); !status)
                    {
                        return status;
                    }
                    remove_at(h, i);
                    changed = true;
                }
                else if (edited && !initialize && h == root && le16(h + 2) == 1 && le16(c + 2) <= 4)
                {
                    // Move the last short child back into the inode.
                    if (auto status = release(child, 1); !status)
                    {
                        return status;
                    }
                    for (usize j = 0; j < 60; ++j)
                    {
                        root[j] = c[j];
                    }
                    put_le16(root + 4, 4);
                    changed = true;
                    break;
                }
                else if (edited)
                {
                    put_le32(e, le32(c + 12));
                    changed = true;
                    seal_extent_block(ino, node, buffer);
                    if (auto status = write_block(child, buffer); !status)
                    {
                        return status;
                    }
                }
                if (key <= first)
                {
                    break;
                }
                continue;
            }
            const u32 length = entry_length(e), block = le32(e + 8);
            const u32 left = key < first ? first - key : 0;
            if (left >= length)
            {
                break;
            }
            const u32 stop = end - key < length ? end - key : length;
            const u32 right = length - stop;
            const u16 flag = le16(e + 4) > 32768 ? 32768 : 0;
            if (initialize)
            {
                if (!flag || block + left != initialize || stop != left + 1)
                {
                    return io_status(corrupt_tree());
                }
                if (!left && !right)
                {
                    put_le16(e + 4, 1);
                    changed = true;
                    continue;
                }
                reinsert = true;
            }
            else if (auto status = release(block + left, stop - left); !status)
            {
                return status;
            }
            changed = true;
            if (!left && !right)
            {
                remove_at(h, i);
                continue;
            }
            if (left)
            {
                put_le16(e + 4, flag + left);
            }
            if (right)
            {
                std::array<std::byte, 12> tail{};
                put_le32(tail.data(), key + stop);
                put_le16(tail.data() + 4, flag + right);
                put_le32(tail.data() + 8, block + stop);
                if (!left)
                {
                    for (usize j = 0; j < tail.size(); ++j)
                    {
                        e[j] = tail[j];
                    }
                }
                else if (le16(h + 2) < le16(h + 4))
                {
                    insert_at(h, i + 1, tail.data());
                }
                else
                {
                    spill_unwritten = flag != 0;
                    spill = key + stop;
                    physical = block + stop;
                    count = right;
                }
            }
        }
        return {};
    };
    bool changed{};
    if (auto status = visit(visit, root, le16(root + 6), changed); !status)
    {
        return status;
    }
    if (!le16(root + 2))
    {
        put_le16(root + 6, 0);
    }
    if (count)
    {
        const auto charged = le32(node.data() + 28);
        if (charged < count * sectors)
        {
            return io_status(corrupt_tree());
        }
        put_le32(node.data() + 28, charged - count * sectors);
        for (u32 i = 0; i < count; ++i)
        {
            if (auto status = extent_insert(ino, node, spill + i, physical + i, spill_unwritten); !status)
            {
                return status;
            }
        }
    }
    if (reinsert)
    {
        const auto charged = le32(node.data() + 28);
        if (charged < sectors)
        {
            return io_status(corrupt_tree());
        }
        put_le32(node.data() + 28, charged - sectors);
        return extent_insert(ino, node, first, initialize);
    }
    return initialize && !changed ? io_status(corrupt_tree()) : Status::success();
}

// Frees every mapping at or after logical block `keep` and every tree block
// that becomes empty; an emptied tree returns to an empty inline root.
Status Ext4FileSystem::extent_truncate(u32 ino, Inode& node, u32 keep, bool can_yield)
{
    std::byte* root = node.data() + 40;
    const u16 block_max = static_cast<u16>((block_size_ - 12) / 12);
    const u32 sectors = block_size_ / 512;
    if (le16(root) != extent_magic || le16(root + 4) != 4 || le16(root + 2) > 4 || le16(root + 6) > max_depth)
    {
        return Status::unsupported("ext4 extent root layout");
    }
    // A synchronous drain would hold the gate across every extra commit.
    u32 remaining = can_yield ? 4096u : ~u32{0};
    const auto release = [&](u32 block, u32 count) -> Status
    {
        for (u32 i = 0; i < count; ++i)
        {
            if (auto status = free_number(block + i, false); !status.ok())
            {
                return status;
            }
        }
        remaining = remaining > count ? remaining - count : 0;
        put_le32(node.data() + 28, le32(node.data() + 28) - count * sectors);
        return Status::success();
    };
    usize limit{};
    bool more{};
    // Returns through `emptied` whether the node lost all of its entries.
    const auto truncate_node = [&](auto&& self, std::byte* h, usize depth, bool& emptied) -> Status
    {
        for (usize i = le16(h + 2); i-- > 0;)
        {
            if (!remaining || transaction_count_ >= limit)
            {
                more = true;
                break;
            }
            auto* e = h + 12 + i * 12;
            const u32 key = le32(e);
            if (!depth)
            {
                const u32 length = entry_length(e), start = le32(e + 8);
                if (le16(e + 6) || !length || !data_range(start, length))
                {
                    return io_status(corrupt_tree());
                }
                const u32 retain = key < keep ? keep - key : 0;
                u32 left = length;
                // One extent can span more groups than the transaction can hold.
                while (left > retain && remaining && transaction_count_ < limit)
                {
                    const u32 group = (start + left - 1 - first_data_) / blocks_per_group_;
                    const u32 begin = group_layout_[group].begin;
                    u32 first = begin > start + retain ? begin - start : retain;
                    if (left - first > remaining)
                    {
                        first = left - remaining;
                    }
                    if (auto status = release(start + first, left - first); !status)
                    {
                        return status;
                    }
                    left = first;
                }
                if (!left)
                {
                    remove_at(h, i);
                    continue;
                }
                if (left < length)
                {
                    put_le16(e + 4, static_cast<u16>(left + (le16(e + 4) > 32768 ? 32768u : 0u)));
                }
                more = left > retain;
                break;
            }
            const u32 child = le32(e + 4);
            if (le16(e + 8) || !data_block(child))
            {
                return io_status(corrupt_tree());
            }
            Block buffer{};
            if (auto status = read_block(child, buffer); !status.ok())
            {
                return status;
            }
            auto* c = buffer.data();
            if (le16(c) != extent_magic || le16(c + 4) != block_max || le16(c + 2) > block_max
                || le16(c + 6) != depth - 1
                || (metadata_csum_
                    && extent_block_checksum(inode_seed_of(ino, node), c) != le32(c + extent_tail_offset(c))))
            {
                return io_status(corrupt_tree());
            }
            bool child_empty = false;
            if (auto status = self(self, c, depth - 1, child_empty); !status)
            {
                return status;
            }
            if (child_empty)
            {
                if (auto status = release(child, 1); !status)
                {
                    return status;
                }
                remove_at(h, i);
            }
            else
            {
                seal_extent_block(ino, node, buffer);
                if (auto status = write_block(child, buffer); !status)
                {
                    return status;
                }
                // The first key of a surviving child never changes here.
            }
            if (more || key < keep)
            {
                break;
            }
        }
        emptied = le16(h + 2) == 0;
        return Status::success();
    };
    bool emptied = false;
    bool continuing = checkpoint_.truncate_ino != 0;
    const bool linked = mounted_ && le16(node.data() + 26);
    for (;;)
    {
        usize budget = credits::prune;
        if (continuing)
        {
            // Later steps own the empty transaction. Short rings keep the small bound.
            if (journal_reserve(transaction_capacity))
            {
                budget = transaction_capacity - (credits::truncate - credits::prune);
            }
            else if (auto status = journal_reserve(credits::truncate); !status)
            {
                return status;
            }
        }
        limit = transaction_count_ + budget;
        more = false;
        if (auto status = truncate_node(truncate_node, root, le16(root + 6), emptied); !status)
        {
            return status;
        }
        if (!more)
        {
            break;
        }
        // Recovery and detached files already have a durable owner for the work.
        if (linked && !continuing)
        {
            if (auto status = orphan_add(ino, node); !status)
            {
                return status;
            }
        }
        if (can_yield || checkpoint_.truncate_ino)
        {
            // Even a draining checkpoint owns the next commit.
            checkpoint_.truncate_ino = ino;
            return {};
        }
        if (auto status = save_inode(ino, node); !status)
        {
            return status;
        }
        if (auto status = journal_commit(); !status)
        {
            return status;
        }
        continuing = true;
    }
    checkpoint_.truncate_ino = 0;
    if (linked && continuing)
    {
        if (auto status = orphan_remove(ino, node); !status)
        {
            return status;
        }
        put_le32(node.data() + 20, 0);
    }
    if (emptied)
    {
        for (usize j = 12; j < 60; ++j)
        {
            root[j] = std::byte{0};
        }
        put_le16(root + 2, 0);
        put_le16(root + 6, 0);
        return Status::success();
    }
    // A root with one child that fits inline absorbs it, level by level, so
    // a shrunken file keeps the shortest tree (as e2fsck expects).
    while (le16(root + 6) && le16(root + 2) == 1)
    {
        const u32 child = le32(root + 16);
        Block buffer{};
        if (auto status = read_block(child, buffer); !status.ok())
        {
            return status;
        }
        const auto* c = buffer.data();
        if (le16(c) != extent_magic || le16(c + 6) + 1u != le16(root + 6))
        {
            return io_status(corrupt_tree());
        }
        if (le16(c + 2) > 4)
        {
            break;
        }
        for (usize j = 12; j < 60; ++j)
        {
            root[j] = c[j];
        }
        put_le16(root + 2, le16(c + 2));
        put_le16(root + 6, le16(c + 6));
        if (auto status = release(child, 1); !status)
        {
            return status;
        }
    }
    return Status::success();
}

Status Ext4FileSystem::continue_truncate(bool can_yield)
{
    const u32 ino = checkpoint_.truncate_ino;
    auto record = inode(ino);
    if (!record)
    {
        return record.status();
    }
    const u64 size = le32(record.value().data() + 4);
    const auto keep = static_cast<u32>((size + block_size_ - 1) / block_size_);
    if (auto status = extent_truncate(ino, record.value(), keep, can_yield); !status)
    {
        return status;
    }
    return save_inode(ino, record.value());
}

} // namespace ok::fs
