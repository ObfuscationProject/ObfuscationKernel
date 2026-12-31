// Durable ext4 profile: feature admission, the JBD2 ordered-mode transaction
// writer, mount-time journal recovery, block-group accounting with
// metadata_csum and uninitialised groups, and the orphan list.
//
// Ordered batches (see EXT4_DURABLE_WRITER.md):
//   1. fresh data reaches home before the log exposes its allocation;
//   2. the journal superblock, recovery marker and log are flushed before commit;
//   3. the commit block and its barrier precede home metadata and overwrites;
//   4. the home barrier retires the batch.
// Only the newest committed transaction is ever replayable, so freed blocks
// need no revoke records; a block freed by the running transaction is not
// reallocated until it commits.

#include "ext4/checksum.hpp"
#include "ext4/credits.hpp"
#include "ext4/latch.hpp"
#include "ext4/metadata_cache.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/arch/realtime.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "path_metrics.hpp"
#include "split_sync.hpp"

namespace ok::fs
{
namespace
{
using namespace ext4_detail;

constexpr u32 jbd2_magic = 0xc03b3998;
constexpr u32 jbd2_descriptor = 1, jbd2_commit = 2, jbd2_superblock_v2 = 4, jbd2_revoke = 5;
constexpr u32 jbd2_revoke_feature = 1, jbd2_64bit = 2, jbd2_csum_v2 = 8, jbd2_csum_v3 = 16;
constexpr u32 tag_escape = 1, tag_same_uuid = 2, tag_last = 8;

constexpr u32 compat_journal = 0x4, compat_ext_attr = 0x8, compat_resize_inode = 0x10, compat_dir_index = 0x20,
              compat_orphan_file = 0x1000;
constexpr u32 incompat_filetype = 0x2, incompat_recover = 0x4, incompat_extents = 0x40, incompat_64bit = 0x80,
              incompat_flex_bg = 0x200, incompat_csum_seed = 0x2000, incompat_largedir = 0x4000,
              incompat_inline_data = 0x8000;
constexpr u32 ro_sparse = 0x1, ro_large_file = 0x2, ro_huge_file = 0x8, ro_gdt_csum = 0x10, ro_dir_nlink = 0x20,
              ro_extra_isize = 0x40, ro_metadata_csum = 0x400, ro_orphan_present = 0x10000;
constexpr u32 orphan_block_magic = 0x0b10ca04;
constexpr u32 extents_flag = 0x80000;
constexpr u16 extent_magic = 0xf30a;

// During the superblock phases the batch contains just one transfer.
// Checkpoint::count tracks the step instead of the number of data runs.
namespace control
{
enum Step : usize
{
    read_log,
    write_log,
    read_marker,
    write_marker,
    flush_marker
};

void patch_log(std::byte* bytes, u32 sequence, u32 start, bool v3, bool upgrade)
{
    if (upgrade)
    {
        put_be32(bytes + 40, (be32(bytes + 40) | jbd2_csum_v3) & ~jbd2_csum_v2);
        bytes[80] = std::byte{4};
    }
    put_be32(bytes + 24, sequence);
    put_be32(bytes + 28, start);
    if (v3 || upgrade)
    {
        put_be32(bytes + jbd2_superblock_checksum_offset, jbd2_superblock_checksum(bytes));
    }
}
} // namespace control

Status corrupt_journal(std::string_view message)
{
    return Status::io_error(message);
}

void patch_recovery(std::byte* s, bool on)
{
    u32 incompat = le32(s + 96);
    incompat = on ? (incompat | incompat_recover) : (incompat & ~incompat_recover);
    put_le32(s + 96, incompat);
    if (le32(s + 100) & ro_metadata_csum)
    {
        put_le32(s + superblock_checksum_offset, superblock_checksum(s));
    }
}

// Whether a torn write of the logged superblock explains the one on disk. One
// sector must be the logged one. The other may only differ in fields that this
// writer changes: free counts, orphan head and orphan flag, then the checksum.
bool torn_superblock(const std::byte* disk, const std::byte* logged)
{
    constexpr usize sector = 512;
    bool first = true, second = true;
    for (usize at = 0; at < 1024; at += 4)
    {
        u32 change = le32(disk + at) ^ le32(logged + at);
        if (!change)
        {
            continue;
        }
        (at < sector ? first : second) = false;
        if (at == 100)
        {
            change &= ~ro_orphan_present;
        }
        if (change && at != 12 && at != 16 && at != 232 && at != superblock_checksum_offset)
        {
            return false;
        }
    }
    return first || second;
}

struct Tag
{
    u32 target{};
    u32 checksum{};
    bool escape{};
};

struct RevokeEntry
{
    u32 block{};
    u32 sequence{};
};

constexpr usize revoke_capacity = 256;

// Sequence numbers wrap; JBD2 compares them as signed differences.
bool sequence_after_or_equal(u32 a, u32 b)
{
    return static_cast<i32>(a - b) >= 0;
}
} // namespace

Status Ext4FileSystem::admit_durable(const std::byte* s, bool writable)
{
    const u32 compat = le32(s + 92), incompat = le32(s + 96), ro = le32(s + 100);
    constexpr u32 compat_allowed =
        compat_journal | compat_ext_attr | compat_resize_inode | compat_dir_index | compat_orphan_file;
    constexpr u32 incompat_required = incompat_filetype | incompat_extents;
    constexpr u32 incompat_allowed = incompat_required | incompat_recover | incompat_64bit | incompat_flex_bg
                                     | incompat_csum_seed | incompat_largedir | incompat_inline_data;
    constexpr u32 ro_allowed = ro_sparse | ro_large_file | ro_huge_file | ro_gdt_csum | ro_dir_nlink | ro_extra_isize
                               | ro_metadata_csum | ro_orphan_present;
    if ((compat & ~compat_allowed) || (incompat & incompat_required) != incompat_required
        || (incompat & ~incompat_allowed) || (ro & ~ro_allowed))
    {
        return Status::unsupported("unsupported ext4 durable feature set");
    }
    if (le32(s + 72) || le32(s + 76) != 1)
    {
        return Status::unsupported("ext4 durable profile requires a dynamic Linux superblock");
    }
    if (le32(s + 224) != 8 || le32(s + 228) || !all_zero(s + 208, 16))
    {
        return Status::unsupported("ext4 durable profile requires an internal journal inode");
    }
    // 64bit: 64-byte descriptors, and every high half of the block counts
    // zero (the writer's block numbers are 32-bit).
    const u16 descriptor = le16(s + 254);
    if (incompat & incompat_64bit)
    {
        if (descriptor != 64)
        {
            return Status::unsupported("ext4 64-bit descriptors other than 64 bytes");
        }
        if (le32(s + 0x150) || le32(s + 0x154) || le32(s + 0x158))
        {
            return Status::unsupported("ext4 beyond 2^32 blocks");
        }
        desc_size_ = 64;
    }
    else if (descriptor && descriptor != 32)
    {
        return Status::unsupported("ext4 descriptor size without the 64bit feature");
    }
    else
    {
        desc_size_ = 32;
    }
    if ((incompat & incompat_csum_seed) && !(ro & ro_metadata_csum))
    {
        return Status::io_error("ext4 checksum seed without metadata_csum");
    }
    metadata_csum_ = (ro & ro_metadata_csum) != 0;
    if (metadata_csum_)
    {
        if (std::to_integer<u8>(s[0x175]) != 1)
        {
            return Status::unsupported("ext4 metadata checksum type");
        }
        if (superblock_checksum(s) != le32(s + superblock_checksum_offset))
        {
            return Status::io_error("ext4 superblock checksum mismatch");
        }
        csum_seed_ = filesystem_seed(s, (incompat & incompat_csum_seed) != 0);
    }
    if ((ro & ro_gdt_csum) && metadata_csum_)
    {
        return Status::io_error("ext4 uninit_bg together with metadata_csum");
    }
    gdt_csum_ = (ro & ro_gdt_csum) != 0;
    // largedir: htree directories with two node levels.
    largedir_ = (incompat & incompat_largedir) != 0;
    inline_data_ = (incompat & incompat_inline_data) != 0;
    if (inline_data_ && le16(s + 88) != 256)
    {
        return Status::unsupported("ext4 inline data needs 256-byte inodes");
    }
    // orphan_file: Linux records orphans in this file's blocks; the writer
    // reclaims them at a writable mount and keeps its own on the classic list.
    orphan_file_ = (compat & compat_orphan_file) ? le32(s + 0x280) : 0;
    if ((compat & compat_orphan_file) && (orphan_file_ < 3 || orphan_file_ > le32(s)))
    {
        return Status::io_error("ext4 orphan file inode is invalid");
    }
    if ((ro & ro_orphan_present) && !orphan_file_)
    {
        return Status::io_error("ext4 orphans present without an orphan file");
    }
    for (usize i = 0; i < 16; ++i)
    {
        uuid_[i] = s[0x68 + i];
    }
    // metadata_csum and uninit_bg (crc16 descriptors) carry the uninitialised
    // group semantics.
    uninit_groups_ = metadata_csum_ || gdt_csum_;
    flex_bg_ = (incompat & incompat_flex_bg) != 0;
    dir_index_ = (compat & compat_dir_index) != 0;
    if (dir_index_)
    {
        const u8 hash = std::to_integer<u8>(s[0xfc]);
        if (hash > 2)
        {
            return Status::unsupported("ext4 default directory hash");
        }
        default_hash_ = hash;
        for (usize i = 0; i < 4; ++i)
        {
            hash_seed_[i] = le32(s + 0xec + i * 4);
        }
        unsigned_hash_ = (le32(s + 0x160) & 2u) != 0;
    }
    if (!(compat & compat_resize_inode) && le16(s + 206))
    {
        return Status::io_error("ext4 reserved descriptor blocks without resize_inode");
    }
    reserved_gdt_ = (compat & compat_resize_inode) ? le16(s + 206) : 0;
    extra_isize_ = 0;
    if (le16(s + 88) == 256)
    {
        // Linux's default extra space: holds i_checksum_hi and the time extensions.
        u16 want = le16(s + 0x15e);
        const u16 minimum = le16(s + 0x15c);
        if (want < 32 || want > 128 || want % 4)
        {
            want = 32;
        }
        if (minimum > want && minimum <= 128 && !(minimum % 4))
        {
            want = minimum;
        }
        extra_isize_ = want;
    }
    // Replay can retire the log before orphan cleanup reaches disk.
    if (!writable && !(incompat & incompat_recover) && (le32(s + 232) || (ro & ro_orphan_present)))
    {
        return Status::denied("ext4 orphan cleanup needs a writable mount");
    }
    profile_ = Ext4WriterProfile::durable;
    return Status::success();
}

Result<u32> Ext4FileSystem::journal_physical(u32 logical) const
{
    for (u32 i = 0; i < journal_.run_count; ++i)
    {
        const auto& run = journal_.runs[i];
        if (logical >= run.logical && logical - run.logical < run.length)
        {
            return run.physical + (logical - run.logical);
        }
    }
    return corrupt_journal("ext4 journal block outside the journal inode");
}

Status Ext4FileSystem::journal_read(u32 logical, Block& out) const
{
    auto physical = journal_physical(logical);
    if (!physical)
    {
        return physical.status();
    }
    return io_status(
        device_->read_blocks(static_cast<u64>(physical.value()) * (block_size_ / 512), {out.data(), block_size_})
    );
}

Status Ext4FileSystem::journal_write(u32 logical, const Block& data)
{
    auto physical = journal_physical(logical);
    if (!physical)
    {
        return physical.status();
    }
    return io_status(
        device_->write_blocks(static_cast<u64>(physical.value()) * (block_size_ / 512), {data.data(), block_size_})
    );
}

Status Ext4FileSystem::load_journal()
{
    auto record = inode(8);
    if (!record)
    {
        return record.status();
    }
    const auto* p = record.value().data();
    if ((le16(p) & mode_type_mask) != mode_regular || !(le32(p + 32) & extents_flag) || le16(p + 40) != extent_magic)
    {
        return Status::unsupported("ext4 journal inode must be an extent-mapped regular file");
    }
    const u32 size = le32(p + 4);
    if (size % block_size_)
    {
        return corrupt_journal("ext4 journal inode size");
    }
    const u32 blocks = size / block_size_;
    // Collect the mapping: the inline root, or one level of leaves.
    journal_.run_count = 0;
    u32 expected = 0;
    const auto add_leaf = [&](const std::byte* header, usize available) -> Status
    {
        const u16 entries = le16(header + 2);
        if (le16(header) != extent_magic || entries > le16(header + 4) || le16(header + 4) > (available - 12) / 12
            || le16(header + 6))
        {
            return corrupt_journal("ext4 journal extent leaf");
        }
        for (u16 i = 0; i < entries; ++i)
        {
            const auto* e = header + 12 + i * 12;
            const u32 logical = le32(e), length = le16(e + 4), physical = le32(e + 8);
            if (!length || length > 32768 || le16(e + 6) || logical != expected || physical >= blocks_
                || length > blocks_ - physical)
            {
                return Status::unsupported("ext4 journal must be a dense initialized mapping");
            }
            if (journal_.run_count == journal_.runs.size())
            {
                return Status::unsupported("ext4 journal mapping is too fragmented");
            }
            journal_.runs[journal_.run_count++] = {logical, physical, length};
            expected += length;
        }
        return Status::success();
    };
    const auto* root = p + 40;
    if (le16(root + 6) == 0)
    {
        if (auto status = add_leaf(root, 60); !status)
        {
            return status;
        }
    }
    else if (le16(root + 6) == 1)
    {
        const u16 entries = le16(root + 2);
        if (entries > 4)
        {
            return corrupt_journal("ext4 journal extent root");
        }
        for (u16 i = 0; i < entries; ++i)
        {
            const auto* index = root + 12 + i * 12;
            if (le16(index + 8) || !data_block(le32(index + 4)))
            {
                return corrupt_journal("ext4 journal extent index");
            }
            Block leaf{};
            if (auto status = read_block(le32(index + 4), leaf); !status)
            {
                return status;
            }
            if (auto status = add_leaf(leaf.data(), block_size_); !status)
            {
                return status;
            }
        }
    }
    else
    {
        return Status::unsupported("ext4 journal extent depth");
    }
    if (expected < blocks || blocks < 1024)
    {
        return Status::unsupported("ext4 journal is smaller than 1024 mapped blocks");
    }
    journal_.blocks = blocks;
    Block super{};
    if (auto status = journal_read(0, super); !status)
    {
        return status;
    }
    const auto* j = super.data();
    if (be32(j) != jbd2_magic || be32(j + 4) != jbd2_superblock_v2)
    {
        return Status::unsupported("JBD2 v2 journal superblock required");
    }
    const u32 incompat = be32(j + 40);
    if (be32(j + 12) != block_size_ || be32(j + 36) || be32(j + 44)
        || (incompat & ~(jbd2_revoke_feature | jbd2_64bit | jbd2_csum_v3)))
    {
        return Status::unsupported("JBD2 features outside revoke, 64bit and checksum v3");
    }
    const u32 maxlen = be32(j + 16), first = be32(j + 20), start = be32(j + 28);
    if (maxlen < 1024 || maxlen > blocks || !first || first >= maxlen || (start && (start < first || start >= maxlen)))
    {
        return corrupt_journal("JBD2 log bounds");
    }
    if (be32(j + 32))
    {
        return Status::io_error("JBD2 journal recorded an abort; run offline fsck");
    }
    if (be32(j + 64) > 1)
    {
        return Status::unsupported("shared JBD2 journal");
    }
    journal_.csum_v3 = (incompat & jbd2_csum_v3) != 0;
    if (journal_.csum_v3
        && (std::to_integer<u8>(j[80]) != 4
            || jbd2_superblock_checksum(j) != be32(j + jbd2_superblock_checksum_offset)))
    {
        return Status::io_error("JBD2 superblock checksum mismatch");
    }
    journal_.wide = (incompat & jbd2_64bit) != 0;
    journal_.incompat = incompat;
    journal_.seed = jbd2_seed(j + 48);
    journal_.first = first;
    journal_.last = maxlen;
    journal_.sequence = be32(j + 24);
    journal_.head = first;
    journal_.empty_on_disk = start == 0;
    // Linux enables checksum v3 on a metadata_csum volume at mount; this
    // writer does so with its first transaction, when the log is empty.
    journal_.upgrade = metadata_csum_ && !journal_.csum_v3;
    journal_.recover_on_disk = true;
    // A last release must always be able to finish a published unlink.
    return writable_ ? journal_reserve(credits::truncate) : Status::success();
}

// Replays every committed transaction from s_start in three passes: find the
// end of the log, collect revocations, write the surviving blocks home. No
// home block is written before the whole log has been validated. `torn` is a
// primary superblock with a bad checksum: the log must hold its replacement.
Status Ext4FileSystem::recover_journal(const std::byte* torn)
{
    Block super{};
    if (auto status = journal_read(0, super); !status)
    {
        return status;
    }
    const u32 start = be32(super.data() + 28);
    u32 sequence = be32(super.data() + 24);
    const bool v3 = journal_.csum_v3, wide = journal_.wide;
    const usize tag_bytes = v3 ? 16 : (wide ? 12 : 8);
    const usize tail = v3 ? 4 : 0;
    const u32 ring = journal_.last - journal_.first;
    const auto next = [&](u32 position) { return position + 1 == journal_.last ? journal_.first : position + 1; };
    const auto parse_tags = [&](const Block& block, auto&& visit) -> Status
    {
        usize offset = 12;
        while (offset + tag_bytes <= block_size_ - tail)
        {
            const auto* t = block.data() + offset;
            Tag tag{be32(t), 0, false};
            u32 flags, high = 0;
            if (v3)
            {
                flags = be32(t + 4);
                high = be32(t + 8);
                tag.checksum = be32(t + 12);
            }
            else
            {
                flags = be16(t + 6);
                if (wide)
                {
                    high = be32(t + 8);
                }
            }
            offset += tag_bytes;
            if (flags & ~(tag_escape | tag_same_uuid | tag_last))
            {
                return corrupt_journal("JBD2 tag flags");
            }
            if (high)
            {
                return Status::unsupported("JBD2 tag above 32-bit blocks");
            }
            if (!(flags & tag_same_uuid))
            {
                if (offset + 16 > block_size_ - tail)
                {
                    return corrupt_journal("JBD2 tag UUID");
                }
                offset += 16;
            }
            tag.escape = (flags & tag_escape) != 0;
            if (auto status = visit(tag); !status)
            {
                return status;
            }
            if (flags & tag_last)
            {
                return Status::success();
            }
        }
        return corrupt_journal("JBD2 descriptor without a last tag");
    };
    const auto record_ok = [&](const Block& block, u32 type, u32 expected)
    {
        return be32(block.data()) == jbd2_magic && be32(block.data() + 4) == type && be32(block.data() + 8) == expected;
    };
    // Pass 1: scan. A torn or foreign block ends the log; a committed
    // transaction with a bad payload checksum is media corruption.
    u32 committed = 0;
    if (start)
    {
        u32 position = start, scanned = 0;
        bool bad_payload = false;
        Block block{}, payload{};
        while (scanned < ring)
        {
            smp::rcu_checkpoint();
            if (auto status = journal_read(position, block); !status)
            {
                return status;
            }
            if (be32(block.data()) != jbd2_magic || be32(block.data() + 8) != sequence + committed)
            {
                break;
            }
            const u32 type = be32(block.data() + 4);
            const u32 current = sequence + committed;
            if (type == jbd2_descriptor)
            {
                if (v3
                    && jbd2_block_checksum(journal_.seed, block.data(), block_size_, block_size_ - 4)
                           != be32(block.data() + block_size_ - 4))
                {
                    break;
                }
                u32 count = 0;
                u32 at = next(position);
                bool read_failed = false;
                const auto status = parse_tags(
                    block,
                    [&](const Tag& tag) -> Status
                    {
                        if (tag.target >= blocks_)
                        {
                            return Status::invalid_argument("JBD2 tag outside the filesystem");
                        }
                        if (v3)
                        {
                            if (auto read = journal_read(at, payload); !read)
                            {
                                read_failed = true;
                                return read;
                            }
                            if (jbd2_tag_checksum(journal_.seed, current, payload.data(), block_size_) != tag.checksum)
                            {
                                bad_payload = true;
                            }
                        }
                        at = next(at);
                        ++count;
                        return Status::success();
                    }
                );
                if (!status)
                {
                    if (read_failed || status.code() != StatusCode::io_error)
                    {
                        return status;
                    }
                    break;
                }
                scanned += count + 1;
                position = at;
                continue;
            }
            if (type == jbd2_revoke)
            {
                if (v3
                    && jbd2_block_checksum(journal_.seed, block.data(), block_size_, block_size_ - 4)
                           != be32(block.data() + block_size_ - 4))
                {
                    break;
                }
                position = next(position);
                ++scanned;
                continue;
            }
            if (type == jbd2_commit)
            {
                if (v3 && jbd2_block_checksum(journal_.seed, block.data(), block_size_, 16) != be32(block.data() + 16))
                {
                    break;
                }
                if (bad_payload)
                {
                    return Status::io_error("JBD2 committed payload checksum mismatch; run offline fsck");
                }
                ++committed;
                position = next(position);
                ++scanned;
                continue;
            }
            break;
        }
    }
    constexpr auto damaged = "ext4 superblock checksum mismatch";
    if (torn && !committed)
    {
        return Status::io_error(damaged);
    }
    // Pass 2: revocations from committed transactions.
    std::array<RevokeEntry, revoke_capacity> revoked{};
    usize revoke_count = 0;
    const auto walk_committed = [&](auto&& on_descriptor, auto&& on_revoke) -> Status
    {
        u32 position = start;
        Block block{};
        for (u32 index = 0; index < committed;)
        {
            smp::rcu_checkpoint();
            if (auto status = journal_read(position, block); !status)
            {
                return status;
            }
            const u32 current = sequence + index;
            if (record_ok(block, jbd2_descriptor, current))
            {
                u32 at = next(position);
                if (auto status = on_descriptor(block, current, at); !status)
                {
                    return status;
                }
                position = at;
            }
            else if (record_ok(block, jbd2_revoke, current))
            {
                if (auto status = on_revoke(block, current); !status)
                {
                    return status;
                }
                position = next(position);
            }
            else if (record_ok(block, jbd2_commit, current))
            {
                ++index;
                position = next(position);
            }
            else
            {
                return corrupt_journal("JBD2 log changed during recovery");
            }
        }
        return Status::success();
    };
    const auto skip_descriptor = [&](const Block& block, u32, u32& at)
    {
        return parse_tags(
            block,
            [&](const Tag&)
            {
                at = next(at);
                return Status::success();
            }
        );
    };
    if (committed)
    {
        const auto status = walk_committed(
            skip_descriptor,
            [&](const Block& block, u32 current) -> Status
            {
                const u32 width = wide ? 8 : 4;
                const u32 used = be32(block.data() + 12);
                if (used < 16 || used > block_size_ - tail || (used - 16) % width)
                {
                    return corrupt_journal("JBD2 revoke record length");
                }
                for (u32 offset = 16; offset < used; offset += width)
                {
                    if (wide && be32(block.data() + offset))
                    {
                        return Status::unsupported("JBD2 revoke above 32-bit blocks");
                    }
                    const u32 target = be32(block.data() + offset + (wide ? 4 : 0));
                    usize slot = 0;
                    while (slot < revoke_count && revoked[slot].block != target)
                    {
                        ++slot;
                    }
                    if (slot == revoke_count)
                    {
                        if (revoke_count == revoked.size())
                        {
                            return Status::unsupported("JBD2 revoke table capacity exceeded");
                        }
                        revoked[revoke_count++] = {target, current};
                    }
                    else if (sequence_after_or_equal(current, revoked[slot].sequence))
                    {
                        revoked[slot].sequence = current;
                    }
                }
                return Status::success();
            }
        );
        if (!status)
        {
            return status;
        }
        // Pass 3: replay. With a torn superblock a dry walk comes first. Any logged
        // image may explain it: a cut replay leaves a sector of an earlier one.
        Block payload{};
        bool explained = false;
        const auto visit_blocks = [&](bool proving)
        {
            return walk_committed(
                [&](const Block& block, u32 current, u32& at)
                {
                    return parse_tags(
                        block,
                        [&](const Tag& tag) -> Status
                        {
                            const u32 position = at;
                            at = next(at);
                            if (proving && tag.target != 1024 / block_size_)
                            {
                                return Status::success();
                            }
                            for (usize slot = 0; slot < revoke_count; ++slot)
                            {
                                if (revoked[slot].block == tag.target
                                    && sequence_after_or_equal(revoked[slot].sequence, current))
                                {
                                    report_.revoked_blocks += !proving;
                                    return Status::success();
                                }
                            }
                            if (auto read = journal_read(position, payload); !read)
                            {
                                return read;
                            }
                            if (tag.escape)
                            {
                                put_be32(payload.data(), jbd2_magic);
                            }
                            if (tag.target == 1024 / block_size_)
                            {
                                // A logged superblock must not retire replay mid-pass.
                                auto* s = payload.data() + 1024 % block_size_;
                                if (metadata_csum_ && superblock_checksum(s) != le32(s + superblock_checksum_offset))
                                {
                                    return corrupt_journal("ext4 replay superblock checksum mismatch");
                                }
                                patch_recovery(s, true);
                                if (proving)
                                {
                                    explained |= torn_superblock(torn, s);
                                    return Status::success();
                                }
                            }
                            ++report_.replayed_blocks;
                            return io_status(device_->write_blocks(
                                static_cast<u64>(tag.target) * (block_size_ / 512),
                                {payload.data(), block_size_}
                            ));
                        }
                    );
                },
                [&](const Block&, u32) { return Status::success(); }
            );
        };
        if (torn)
        {
            if (auto proof = visit_blocks(true); !proof || !explained)
            {
                return proof ? Status::io_error(damaged) : proof;
            }
        }
        if (auto replay = visit_blocks(false); !replay)
        {
            return replay;
        }
        if (auto status = io_status(device_->flush()); !status)
        {
            return status;
        }
    }
    report_.replayed_transactions += committed;
    // Finish every recovery read before retiring the log.
    std::array<std::byte, 1024> recovered{};
    if (auto status = io_status(device_->read_blocks(2, recovered)); !status)
    {
        return status;
    }
    // Empty the log, then clear needs_recovery on the recovered superblock.
    control::patch_log(super.data(), sequence + committed, 0, v3, false);
    if (auto status = journal_write(0, super); !status)
    {
        return status;
    }
    if (auto status = io_status(device_->flush()); !status)
    {
        return status;
    }
    journal_.empty_on_disk = true;
    patch_recovery(recovered.data(), false);
    if (auto status = io_status(device_->write_blocks(2, recovered)); !status)
    {
        return status;
    }
    return io_status(device_->flush());
}

usize Ext4FileSystem::transaction_slot(u32 block) const
{
    for (usize slot = 0; slot < transaction_count_; ++slot)
    {
        if (transaction_blocks_[slot] == block)
        {
            return slot;
        }
    }
    return transaction_capacity;
}

// Sets or clears needs_recovery on the home superblock (and on a staged copy,
// so a checkpoint cannot undo it), then flushes.
Status Ext4FileSystem::set_recovery_flag(bool on, bool defer_flush)
{
    std::array<std::byte, 1024> super{};
    if (auto status = io_status(device_->read_blocks(2, super)); !status)
    {
        return status;
    }
    patch_recovery(super.data(), on);
    if (auto status = io_status(device_->write_blocks(2, super)); !status)
    {
        return status;
    }
    if (const auto slot = transaction_slot(1024 / block_size_); slot < transaction_count_)
    {
        patch_recovery(transaction_data_[slot].data() + 1024 % block_size_, on);
    }
    if (defer_flush)
    {
        return {};
    }
    if (auto status = io_status(device_->flush()); !status)
    {
        return status;
    }
    journal_.recover_on_disk = on;
    return Status::success();
}

void Ext4FileSystem::journal_abort()
{
    io_ino_ = 0;
    delayed_.count = delayed_.capacity = 0;
    lazy_pending_ = false;
    static_cast<void>(nodes_[0].cache_.clear());
    blocks_counted_ = false;
    transaction_count_ = 0;
    undo_count_ = undo_base_ = 0;
    undo_overflow_ = false;
    batch_pending_ = 0;
    batch_clock_ = false;
    batch_freed_ = 0;
    batch_allocated_ = false;
}

void Ext4FileSystem::undo_begin()
{
    undo_allocated_ = 0;
    undo_count_ = 0;
    undo_base_ = transaction_count_;
    undo_overflow_ = false;
    undo_mutated_ = false;
    undo_access_ = false;
    undo_active_ = true;
}

bool Ext4FileSystem::undo_changed() const
{
    return undo_mutated_ || transaction_count_ > undo_base_ || undo_count_ || undo_overflow_;
}

void Ext4FileSystem::undo_checkpoint()
{
    if (!undo_active_)
    {
        return;
    }
    undo_mutated_ = true;
    undo_allocated_ = 0;
    undo_count_ = 0;
    undo_base_ = transaction_count_;
    undo_overflow_ = false;
}

// Saves a batch block's image before the running operation first changes it.
Status Ext4FileSystem::undo_save(usize slot)
{
    if (!undo_active_ || slot >= undo_base_)
    {
        return Status::success();
    }
    for (usize i = 0; i < undo_count_; ++i)
    {
        if (undo_slot_[i] == slot)
        {
            return Status::success();
        }
    }
    if (undo_count_ == undo_capacity)
    {
        // Past this point a failure cannot be undone; it quarantines instead.
        undo_overflow_ = true;
        return Status::success();
    }
    undo_slot_[undo_count_] = static_cast<u32>(slot);
    undo_block_[undo_count_] = transaction_blocks_[slot];
    OK_PATH_COUNT(undo_images);
    bulk::copy(undo_data_[undo_count_].data(), transaction_data_[slot].data(), block_size_);
    ++undo_count_;
    return Status::success();
}

// Restores the batch to its state before the failed operation.
void Ext4FileSystem::undo_abort()
{
    if (!undo_active_)
    {
        return;
    }
    if (undo_overflow_)
    {
        if (!failed_)
        {
            ext4_detail::latch_record.note(ext4_detail::latch_site::undo_overflow, "ext4 undo log overflowed");
        }
        failed_ = true;
        journal_abort();
        return;
    }
    for (usize i = 0; i < undo_count_; ++i)
    {
        transaction_blocks_[undo_slot_[i]] = undo_block_[i];
        sealed_inode_[undo_slot_[i]] = 0;
        bulk::copy(transaction_data_[undo_slot_[i]].data(), undo_data_[i].data(), block_size_);
    }
    if (undo_count_ || transaction_count_ > undo_base_)
    {
        // A partial page may have taken the last block before failing.
        if (blocks_counted_)
        {
            blocks_left_ += undo_allocated_;
        }
        ++report_.aborted_operations;
    }
    transaction_count_ = undo_base_;
    undo_count_ = 0;
}

Status Ext4FileSystem::transaction_forget(u32 block)
{
    MetadataCache::forget(nodes_[0].cache_, block);
    const auto slot = transaction_slot(block);
    if (slot >= transaction_count_)
    {
        return Status::success();
    }
    if (slot < undo_base_)
    {
        if (auto status = undo_save(slot); !status)
        {
            return status;
        }
    }
    transaction_blocks_[slot] = ~u32{0};
    return Status::success();
}

bool Ext4FileSystem::batch_due() const
{
    if (batch_operations_ <= 1 || batch_pending_ >= batch_operations_
        || transaction_count_ + operation_reserve > transaction_capacity)
    {
        return true;
    }
    if (write_back() && report_.dirty_pages * 2 > cache_account_.limit())
    {
        return true;
    }
    // Age, on the last monotonic time commit_due() was given.
    if (batch_seconds_ && batch_clock_ && clock_known_)
    {
        if (clock_ns_ < batch_started_ns_ || clock_ns_ - batch_started_ns_ >= u64{batch_seconds_} * 1'000'000'000u)
        {
            return true;
        }
    }
    return false;
}

// Ends a successful operation inside the running batch.
Status Ext4FileSystem::batch_finish(SyncTicket* ticket)
{
    // An operation that only read a file or directory staged its access time.
    // That is no operation of the batch: it joins the running transaction and
    // goes home with the next commit, but neither counts nor starts the
    // batch's age, so reading alone never flushes the device (lazytime). Only
    // journal pressure makes it commit, and a mount that commits every
    // operation (batch_operations 1).
    const bool access = undo_access_ && !undo_mutated_ && !undo_overflow_ && transaction_count_ == undo_access_count_
                        && undo_count_ == undo_access_saved_;
    const bool mutated = undo_active_ && !access && undo_changed();
    if (mutated)
    {
        // The batch's age counts from the last housekeeping time (at most
        // one housekeeping interval early); without one the first
        // housekeeping call that sees the batch starts it.
        if (!batch_pending_)
        {
            batch_clock_ = clock_known_;
            batch_started_ns_ = clock_ns_;
        }
        ++batch_pending_;
    }
    if ((transaction_count_ || (write_back() && report_.dirty_pages)) && batch_due())
    {
        return data_flush(ticket);
    }
    return Status::success();
}

Status Ext4FileSystem::reserve_blocks(u32 count)
{
    if (!durable() || !batch_freed_ || !transaction_count_)
    {
        return Status::success();
    }
    Block super{};
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    const u32 free = le32(super.data() + 1024 % block_size_ + 12);
    if (free >= batch_freed_ && free - batch_freed_ >= u64{count} + delayed_.count)
    {
        return Status::success();
    }
    return data_flush();
}

bool Ext4FileSystem::journal_fits(usize count) const
{
    // Leave room for the previous log until the new commit is durable.
    const bool v3 = journal_.csum_v3 || journal_.upgrade;
    const usize tag = v3 ? 16 : (journal_.wide ? 12 : 8);
    const usize per = (block_size_ - 12 - (v3 ? 4 : 0) - 16) / tag;
    return count <= transaction_capacity && 2 * (count + (count + per - 1) / per + 1) <= journal_.last - journal_.first;
}

Status Ext4FileSystem::journal_reserve(usize blocks, u32 allocations)
{
    if (!durable())
    {
        return {};
    }
    if (!journal_fits(blocks))
    {
        return Status::overflow("ext4 operation exceeds journal capacity");
    }
    if (journal_fits(transaction_count_ + blocks + (delayed_.count ? 3 : 0))
        && (!undo_active_ || undo_base_ <= undo_capacity || undo_count_ + blocks <= undo_capacity))
    {
        return allocations ? reserve_blocks(allocations) : Status{};
    }
    return journal_commit();
}

Status Ext4FileSystem::journal_commit(SyncTicket* ticket, bool quiesce)
{
    if (!transaction_count_)
    {
        return Status::success();
    }
    if (failed_ || !writable_)
    {
        journal_abort();
        return io_status(Status::io_error("ext4 durable transaction cannot commit"));
    }
    if (delayed_.count)
    {
        const auto active = undo_active_;
        undo_active_ = false;
        auto status = place_small();
        undo_active_ = active;
        if (!status)
        {
            journal_abort();
            return io_status(status);
        }
    }
    return start_checkpoint(ticket, Phase::ordered, quiesce);
}

Status Ext4FileSystem::prepare_journal()
{
    const auto fail = [&](Status status)
    {
        if (!failed_)
        {
            ext4_detail::latch_record.note(ext4_detail::latch_site::journal_commit, status.message());
        }
        failed_ = true;
        transaction_count_ = 0;
        return status.code() == StatusCode::io_error ? status : Status::io_error(status.message());
    };
    // Images of blocks freed inside the batch are dropped, not logged.
    usize live = 0;
    for (usize index = 0; index < transaction_count_; ++index)
    {
        smp::rcu_checkpoint();
        if (transaction_blocks_[index] == ~u32{0})
        {
            continue;
        }
        if (live != index)
        {
            transaction_blocks_[live] = transaction_blocks_[index];
            transaction_data_[live] = transaction_data_[index];
            sealed_inode_[live] = sealed_inode_[index];
        }
        ++live;
    }
    transaction_count_ = live;
    undo_allocated_ = 0;
    if (batch_freed_)
    {
        // Blocks still owned on disk become reusable after this commit.
        blocks_counted_ = false;
    }
    if (!transaction_count_)
    {
        undo_count_ = undo_base_ = 0;
        report_.batched_operations += batch_pending_;
        batch_pending_ = 0;
        batch_clock_ = false;
        batch_freed_ = 0;
        batch_allocated_ = false;
        checkpoint_.phase = Phase::overwrites;
        return {};
    }
    const bool v3 = journal_.csum_v3 || journal_.upgrade, wide = journal_.wide;
    const usize tag_bytes = v3 ? 16 : (wide ? 12 : 8);
    const usize space = block_size_ - 12 - (v3 ? 4 : 0);
    const usize per = 1 + (space - tag_bytes - 16) / tag_bytes;
    const usize count = transaction_count_;
    const usize descriptors = (count + per - 1) / per;
    const usize needed = count + descriptors + 1;
#ifdef OK_HOST_PATH_METRICS
    path_metrics.journal_blocks += static_cast<unsigned>(needed + 1);
    path_metrics.journal_payloads += static_cast<unsigned>(count);
#endif
    if (needed * 2 > journal_.last - journal_.first)
    {
        return fail(Status::overflow("ext4 durable transaction exceeds the journal"));
    }
    auto physical = journal_physical(0);
    if (!physical)
    {
        return fail(physical.status());
    }
    auto& state = checkpoint_;
    state.writes[0].first_block = static_cast<u64>(physical.value()) * (block_size_ / 512);
    state.count = control::read_log;
    state.phase = Phase::marker_flush;
    state.head = journal_.head;
    state.logged = 0;
    state.per_descriptor = per;
    return {};
}

// Preserve a partly built descriptor across batches and ring wrap.
Status Ext4FileSystem::stage_log()
{
    auto& state = checkpoint_;
    auto& block = state.bitmap.data;
    const bool v3 = journal_.csum_v3 || journal_.upgrade, wide = journal_.wide;
    const usize tag_bytes = v3 ? 16 : (wide ? 12 : 8);
    const auto sequence = journal_.sequence;
    const auto advance = [&] { state.head = state.head + 1 == journal_.last ? journal_.first : state.head + 1; };
    state.count = 0;
    const auto stage = [&](u32 position, const std::byte* data) -> Status
    {
        auto physical = journal_physical(position);
        if (!physical)
        {
            return physical.status();
        }
        const auto sector = static_cast<u64>(physical.value()) * (block_size_ / 512);
        auto* prev = state.count ? &state.writes[state.count - 1] : nullptr;
        if (prev && prev->first_block + prev->bytes.size() / 512 == sector
            && prev->bytes.size() <= limits_.bytes - block_size_)
        {
            prev->bytes = {prev->bytes.data(), prev->bytes.size() + block_size_};
        }
        else
        {
            state.writes[state.count++] = {sector, {data, block_size_}};
        }
        return {};
    };
    if (state.phase == Phase::payload)
    {
        const auto first = state.logged - state.logged % state.per_descriptor;
        const auto last =
            first + state.per_descriptor < transaction_count_ ? first + state.per_descriptor : transaction_count_;
        if (state.logged == first)
        {
            state.descriptor = state.head;
            advance();
            block = {};
            put_be32(block.data(), jbd2_magic);
            put_be32(block.data() + 4, jbd2_descriptor);
            put_be32(block.data() + 8, sequence);
        }
        usize offset = 12 + (state.logged - first) * tag_bytes + (state.logged == first ? 0 : 16);
        const auto limit = queue_ ? block::Batch::capacity : 1;
        for (usize queued = 0; queued < limit && state.logged < last; ++queued)
        {
            const auto index = state.logged++;
            const auto* payload = transaction_data_[index].data();
            const bool escape = be32(payload) == jbd2_magic;
            // A tagged batch coalesces adjacent payloads in mount-owned storage.
            if (queue_ || escape)
            {
                auto* copy = state.data.data() + queued * block_size_;
                OK_PATH_COUNT(log_copies);
                bulk::copy(copy, payload, block_size_);
                if (escape)
                {
                    put_be32(copy, 0);
                }
                payload = copy;
            }
            u32 flags = index == first ? 0 : tag_same_uuid;
            if (escape)
            {
                flags |= tag_escape;
            }
            if (index + 1 == last)
            {
                flags |= tag_last;
            }
            auto* t = block.data() + offset;
            put_be32(t, transaction_blocks_[index]);
            if (v3)
            {
                put_be32(t + 4, flags);
                put_be32(t + 8, 0);
                put_be32(t + 12, jbd2_tag_checksum(journal_.seed, sequence, payload, block_size_));
            }
            else
            {
                put_be16(t + 4, 0);
                put_be16(t + 6, static_cast<u16>(flags));
                if (wide)
                {
                    put_be32(t + 8, 0);
                }
            }
            offset += tag_bytes;
            if (index == first)
            {
                for (usize i = 0; i < 16; ++i)
                {
                    block[offset + i] = state.uuid[i];
                }
                offset += 16;
            }
            if (auto status = stage(state.head, payload); !status)
            {
                return status;
            }
            advance();
        }
        return {};
    }
    if (state.phase == Phase::descriptor)
    {
        if (v3)
        {
            put_be32(
                block.data() + block_size_ - 4,
                jbd2_block_checksum(journal_.seed, block.data(), block_size_, block_size_ - 4)
            );
        }
        return stage(state.descriptor, block.data());
    }
    block = {};
    put_be32(block.data(), jbd2_magic);
    put_be32(block.data() + 4, jbd2_commit);
    put_be32(block.data() + 8, sequence);
    if (auto sample = arch::realtime_sample();
        sample && sample.value().value.seconds >= 0 && sample.value().value.nanoseconds < 1000000000u)
    {
        const u64 seconds = static_cast<u64>(sample.value().value.seconds);
        put_be32(block.data() + 48, static_cast<u32>(seconds >> 32));
        put_be32(block.data() + 52, static_cast<u32>(seconds));
        put_be32(block.data() + 56, sample.value().value.nanoseconds);
    }
    if (v3)
    {
        put_be32(block.data() + 16, jbd2_block_checksum(journal_.seed, block.data(), block_size_, 16));
    }
    const auto status = stage(state.head, block.data());
    advance();
    return status;
}

Status Ext4FileSystem::journal_quiesce(SyncTicket* ticket)
{
    if (transaction_count_)
    {
        return journal_commit(ticket, true);
    }
    if (failed_)
    {
        return Status::io_error("ext4 I/O failed; offline fsck required");
    }
    return start_checkpoint(ticket, Phase::overwrites, true);
}

Status Ext4FileSystem::empty_log()
{
    auto& state = checkpoint_;
    if (journal_.empty_on_disk)
    {
        state.phase = Phase::clear_recovery;
        state.count = control::read_marker;
        return {};
    }
    auto physical = journal_physical(0);
    if (!physical)
    {
        return physical.status();
    }
    OK_PATH_COUNT(journal_blocks);
    state.writes[0].first_block = static_cast<u64>(physical.value()) * (block_size_ / 512);
    state.count = control::read_log;
    state.phase = Phase::empty_log;
    return {};
}

Status Ext4FileSystem::start_checkpoint(SyncTicket* ticket, Phase phase, bool quiesce)
{
    auto& state = checkpoint_;
    if (failed_)
    {
        return Status::io_error("ext4 checkpoint failed");
    }
    if (!state.serial)
    {
        state.serial = 1;
    }
    if (state.serial == ~u64{0})
    {
        ticket = nullptr;
    }
    state.phase = phase;
    state.quiesce = quiesce;
    state.cursor = {};
    state.bitmap.group = ~u32{0};
    state.request = {};
    state.home = 0;
    return advance_checkpoint(ticket);
}

void Ext4FileSystem::bind_checkpoint(SyncTicket& ticket)
{
    ticket.mount = this;
    ticket.serial = checkpoint_.serial;
    ticket.waiting = checkpoint_.request.submitted;
    ticket.request = checkpoint_.request.generation;
    ticket.advance = [](void* mount, u64 serial, SyncTicket* next)
    { return static_cast<Ext4FileSystem*>(mount)->resume_checkpoint(serial, next); };
    ticket.ready = [](void* mount, u64 serial, u64 request)
    { return static_cast<Ext4FileSystem*>(mount)->poll_submission(serial, request); };
}

bool Ext4FileSystem::Submission::poll(Ext4FileSystem& mount, bool helping)
{
    if (!retired)
    {
        if (mount.queue_)
        {
            auto& batch = mount.checkpoint_.batch;
            retired = batch.poll(*mount.queue_, helping);
            status = batch.status();
            mount.holder_.wait(batch.starved());
            return retired;
        }
        auto result = mount.submission_->poll();
        status = result.status();
        retired = !result || result.value();
    }
    return retired;
}

// Only the checkpoint finisher consumes the recorded result.
bool Ext4FileSystem::poll_submission(u64 serial, u64 request)
{
    auto& state = checkpoint_;
    {
        // A stale poll must not strand a last release on an idle mount.
        smp::ScopedSpinLock guard(identity_lock_);
        if (!gate_.try_enter())
        {
            return false;
        }
        if (state.serial != serial || state.request.generation != request || !state.request.submitted)
        {
            gate_.leave();
            return true;
        }
    }
    const bool ready = state.request.poll(*this);
    gate_.leave();
    return ready;
}

// Another volume waits for slots which finished requests here still occupy.
// The owner of the checkpoint finds the results at its next poll.
void Ext4FileSystem::poll_for_peer()
{
    {
        // As in poll_submission: no release may meet a gate that only idles.
        smp::ScopedSpinLock guard(identity_lock_);
        if (!gate_.try_enter_peer())
        {
            return;
        }
        if (!checkpoint_.request.submitted)
        {
            gate_.leave();
            return;
        }
    }
    static_cast<void>(checkpoint_.request.poll(*this, true));
    gate_.leave();
}

// The transport borrows frozen transaction blocks and dirty cache frames.
Status Ext4FileSystem::advance_checkpoint(SyncTicket* ticket)
{
    auto& state = checkpoint_;
    const auto fail = [&](Status status)
    {
        state.phase = Phase::idle;
        state.truncate_ino = 0;
        state.request.submitted = false;
        journal_abort();
        return io_status(status);
    };
    // An open orphan still needs a writable recovery even with an empty log.
    const auto keep_recovery = [this]
    {
        smp::ScopedSpinLock guard(identity_lock_);
        return report_.data_lost || detached_;
    };
    bool progressed = false;
    while (state.phase != Phase::idle)
    {
        if (state.request.submitted)
        {
            if (!state.request.poll(*this))
            {
                if (ticket)
                {
                    bind_checkpoint(*ticket);
                    return Status::would_block("ext4 device request in flight");
                }
                if (queue_)
                {
                    static_cast<void>(state.batch.drain(*queue_));
                    continue;
                }
                smp::serve_while_spinning();
                continue;
            }
            state.request.submitted = false;
            if (!state.request.status)
            {
                return fail(state.request.status);
            }
        }
        else
        {
            if (progressed && ticket && ticket->yield && ticket->yield(ticket->started))
            {
                bind_checkpoint(*ticket);
                return Status::would_block("ext4 checkpoint slice");
            }
            progressed = true;
            if (state.phase == Phase::prune)
            {
                undo_begin();
                if (auto status = continue_truncate(ticket != nullptr); !status)
                {
                    return fail(status);
                }
                state.home = 0;
                state.bitmap.group = ~u32{0};
                state.phase = Phase::ordered;
                continue;
            }
            const bool data = state.phase == Phase::ordered || state.phase == Phase::overwrites;
            if (data)
            {
                const bool ordered = state.phase == Phase::ordered;
                // Overwrites cannot go home before commit. Without any
                // allocation there can be no work in the ordered pass.
                auto step = write_back() && report_.dirty_pages && (!ordered || batch_allocated_)
                                ? next_writeback(ordered)
                                : Result<WritebackStep>{WritebackStep::done};
                if (!step)
                {
                    return fail(step.status());
                }
                if (step.value() == WritebackStep::skipped)
                {
                    continue;
                }
                if (step.value() == WritebackStep::done)
                {
                    state.cursor = {};
                    if (ordered)
                    {
                        if (auto status = prepare_journal(); !status)
                        {
                            return fail(status);
                        }
                    }
                    else
                    {
                        state.phase = transaction_count_ ? Phase::home_flush : Phase::data_barrier;
                        if (!transaction_count_)
                        {
                            batch_pending_ = 0;
                            batch_clock_ = false;
                            if (state.quiesce)
                            {
                                if (auto status = empty_log(); !status)
                                {
                                    return fail(status);
                                }
                            }
                        }
                    }
                    continue;
                }
            }
            if (state.phase == Phase::clear_recovery && state.count == control::read_marker
                && (!journal_.recover_on_disk || keep_recovery()))
            {
                state.phase = Phase::final_flush;
                continue;
            }
            const bool log =
                state.phase == Phase::payload || state.phase == Phase::descriptor || state.phase == Phase::commit;
            const bool header = state.phase == Phase::empty_log || state.phase == Phase::clear_recovery
                                || (state.phase == Phase::marker_flush && state.count != control::flush_marker);
            // The legacy submission companion only covers data, home writes and their barriers.
            auto* async =
                ticket && !header && !log && state.phase != Phase::log_flush && state.phase != Phase::marker_flush
                    ? submission_
                    : nullptr;
            if (log)
            {
                if (auto status = stage_log(); !status)
                {
                    return fail(status);
                }
            }
            Status status{};
            if (state.phase == Phase::home)
            {
                const auto remaining = transaction_count_ - state.home;
                state.home_count = !async && !queue_                 ? 1
                                   : remaining < state.writes.size() ? remaining
                                                                     : state.writes.size();
                state.count = 0;
                for (usize i = 0; i < state.home_count; ++i)
                {
                    const auto index = state.home + i;
                    const auto sector = static_cast<u64>(transaction_blocks_[index]) * (block_size_ / 512);
                    const auto* data = transaction_data_[index].data();
                    // Borrow singletons directly. Only a merged run needs packing.
                    auto* prev = state.count ? &state.writes[state.count - 1] : nullptr;
                    if (queue_ && prev && prev->first_block + prev->bytes.size() / 512 == sector
                        && prev->bytes.size() <= limits_.bytes - block_size_)
                    {
                        auto* next = state.data.data() + i * block_size_;
                        if (prev->bytes.size() == block_size_)
                        {
                            bulk::copy(next - block_size_, prev->bytes.data(), block_size_);
                        }
                        bulk::copy(next, data, block_size_);
                        prev->bytes = {next - prev->bytes.size(), prev->bytes.size() + block_size_};
                    }
                    else
                    {
                        state.writes[state.count++] = {sector, {data, block_size_}};
                    }
                }
            }
            if (header)
            {
                // The ordered pass is over. The descriptor does not need this
                // buffer until the journal head and recovery marker are ready.
                const bool marker = state.count >= control::read_marker;
                const bool read = state.count == control::read_log || state.count == control::read_marker;
                const u64 sector = marker ? 2 : state.writes[0].first_block;
                std::span<std::byte> bytes{state.bitmap.data.data(), marker ? 1024u : block_size_};
                if (queue_)
                {
                    state.batch.reset();
                    using Kind = driver::BlockTransfer::Kind;
                    status = read ? state.batch.add({Kind::read, sector, bytes})
                                  : state.batch.add({Kind::write, sector, {}, bytes});
                }
                else
                {
                    status = read ? device_->read_blocks(sector, bytes) : device_->write_blocks(sector, bytes);
                }
            }
            else if (queue_)
            {
                state.batch.reset();
                if (data || log || state.phase == Phase::home)
                {
                    for (usize i = 0; i < state.count; ++i)
                    {
                        const auto& write = state.writes[i];
                        status = state.batch.add(
                            {driver::BlockTransfer::Kind::write,
                             write.first_block,
                             {},
                             write.bytes,
                             state.phase == Phase::commit && limits_.fua}
                        );
                        if (!status)
                        {
                            return fail(status);
                        }
                    }
                }
                else
                {
                    status = state.batch.add({driver::BlockTransfer::Kind::flush});
                }
            }
            else if (data || log || state.phase == Phase::home)
            {
                status = async
                             ? block::wait_out([&] { return async->submit_writes({state.writes.data(), state.count}); })
                             : device_->write_blocks(state.writes[0].first_block, state.writes[0].bytes);
            }
            else
            {
                status = async ? block::wait_out([&] { return async->submit_flush(); }) : device_->flush();
            }
            if (!status)
            {
                return fail(status);
            }
            if (queue_ || async)
            {
                state.request = {.generation = state.request.generation + 1, .submitted = true};
                continue;
            }
        }

        // Advance only on completion, including the durable barrier.
        switch (state.phase)
        {
            case Phase::ordered:
            case Phase::overwrites:
                if (auto status = complete_writeback(state.phase == Phase::ordered); !status)
                {
                    return fail(status);
                }
                break;
            case Phase::empty_log:
            case Phase::clear_recovery:
            case Phase::marker_flush:
            {
                const bool opening = state.phase == Phase::marker_flush;
                auto* bytes = state.bitmap.data.data();
                switch (state.count++)
                {
                    case control::read_log:
                        if (opening)
                        {
                            bulk::copy(state.uuid.data(), bytes + 48, state.uuid.size());
                        }
                        control::patch_log(
                            bytes,
                            journal_.sequence,
                            opening ? state.head : 0,
                            journal_.csum_v3,
                            opening && journal_.upgrade
                        );
                        break;
                    case control::write_log:
                        if (!opening)
                        {
                            state.phase = Phase::empty_flush;
                        }
                        else if (journal_.recover_on_disk)
                        {
                            state.phase = Phase::payload;
                        }
                        break;
                    case control::read_marker:
                        patch_recovery(bytes, opening);
                        break;
                    case control::write_marker:
                        // The logged image must not undo the home marker.
                        if (const auto slot = transaction_slot(1024 / block_size_); slot < transaction_count_)
                        {
                            patch_recovery(transaction_data_[slot].data() + 1024 % block_size_, opening);
                        }
                        if (!opening)
                        {
                            state.phase = Phase::final_flush;
                        }
                        break;
                    case control::flush_marker:
                        journal_.recover_on_disk = true;
                        state.phase = Phase::payload;
                        break;
                    default:
                        return fail(Status::fault("invalid ext4 superblock step"));
                }
                break;
            }
            case Phase::payload:
                if (state.logged == transaction_count_ || !(state.logged % state.per_descriptor))
                {
                    state.phase = Phase::descriptor;
                }
                break;
            case Phase::descriptor:
                state.phase = state.logged == transaction_count_ ? Phase::log_flush : Phase::payload;
                break;
            case Phase::log_flush:
                state.phase = Phase::commit;
                break;
            case Phase::commit:
                state.phase = Phase::commit_flush;
                break;
            case Phase::commit_flush:
                state.phase = Phase::home;
                break;
            case Phase::home:
                state.home += state.home_count;
                if (state.home == transaction_count_)
                {
                    state.phase = Phase::overwrites;
                }
                break;
            case Phase::data_barrier:
                state.phase = Phase::idle;
                break;
            case Phase::home_flush:
                lazy_pending_ = false;
                write_sequence_ += transaction_count_;
                journal_.head = checkpoint_.head;
                ++journal_.sequence;
                journal_.empty_on_disk = false;
                if (journal_.upgrade)
                {
                    journal_.upgrade = false;
                    journal_.csum_v3 = true;
                }
                transaction_count_ = 0;
                undo_count_ = undo_base_ = 0;
                undo_overflow_ = false;
                ++report_.commits;
                report_.batched_operations += batch_pending_;
                batch_pending_ = 0;
                batch_clock_ = false;
                batch_freed_ = 0;
                batch_allocated_ = false;
                if (state.truncate_ino)
                {
                    // A captured caller releases both gates before another tree walk.
                    state.phase = Phase::prune;
                    if (ticket)
                    {
                        bind_checkpoint(*ticket);
                        return Status::would_block("ext4 truncate step");
                    }
                    break;
                }
                state.phase = Phase::idle;
                if (state.quiesce)
                {
                    if (auto status = empty_log(); !status)
                    {
                        return fail(status);
                    }
                }
                break;
            case Phase::empty_flush:
                journal_.empty_on_disk = true;
                journal_.head = journal_.first;
                state.phase = Phase::clear_recovery;
                break;
            case Phase::final_flush:
                journal_.recover_on_disk = keep_recovery();
                state.phase = Phase::idle;
                break;
            default:
                return fail(Status::fault("invalid ext4 checkpoint phase"));
        }
    }
    // Only successful checkpoints retire their serial. Failure quarantines the mount.
    if (state.serial != ~u64{0})
    {
        ++state.serial;
    }
    return {};
}

u32 Ext4FileSystem::inode_seed_of(u32 ino, const Inode& data) const
{
    return ext4_detail::inode_seed(csum_seed_, ino, le32(data.data() + 0x64));
}

bool Ext4FileSystem::reserved_data(u32 block) const
{
    return block >= delayed_.first && block - delayed_.first < delayed_.count;
}

// Only a single initialized group and an empty inline extent root need
// a constant three additional journal credits, regardless of file count.
Result<bool> Ext4FileSystem::reserve_small(u32 ino, const Inode& record)
{
    if (block_size_ != 4096 || batch_operations_ <= 1 || batch_freed_ || blocks_counted_
        || le16(record.data() + 40) != 0xf30a || le16(record.data() + 42) || le16(record.data() + 44) != 4
        || le16(record.data() + 46) || !(le32(record.data() + 32) & 0x80000) || le32(record.data() + 28)
        || !le16(record.data() + 26))
    {
        return false;
    }
    const auto offset = ((ino - 1) % inodes_per_group_) * inode_size_;
    const auto table = group_layout_[(ino - 1) / inodes_per_group_].table + offset / block_size_;
    if (transaction_slot(table) >= transaction_count_)
    {
        return false;
    }
    if (delayed_.count)
    {
        return delayed_.count < delayed_.capacity;
    }
    const u32 start = next_block_ >= first_data_ && next_block_ < blocks_ ? next_block_ : first_data_;
    const u32 group = (start - first_data_) / blocks_per_group_;
    const auto& layout = group_layout_[group];
    Block buffer;
    if (auto status = read_block(descriptor_block(group), buffer); !status)
    {
        return status;
    }
    const auto* d = buffer.data() + descriptor_offset(group);
    const auto free = le16(d + 12);
    if (!free || (le16(d + 18) & 2))
    {
        return false;
    }
    const BitmapChecksum checksum(d, false, desc_size_, metadata_csum_);
    if (auto status = read_block(layout.block_bitmap, buffer); !status)
    {
        return status;
    }
    if (transaction_slot(layout.block_bitmap) >= transaction_count_)
    {
        if (auto status = checksum.verify(csum_seed_, buffer.data(), blocks_per_group_ / 8); !status)
        {
            return status;
        }
    }
    u32 length{};
    for (u32 at = start; at < layout.end && length < free && length < delayed_.files.size(); ++at)
    {
        const u32 bit = at - layout.begin;
        if ((std::to_integer<u8>(buffer[bit / 8]) & (1u << (bit % 8))) || !data_block(at))
        {
            if (length)
            {
                break;
            }
            continue;
        }
        if (!length)
        {
            delayed_.first = at;
        }
        ++length;
    }
    delayed_.capacity = length;
    if (!length)
    {
        return false;
    }
    if (auto status = read_block(1024 / block_size_, buffer); !status)
    {
        return status;
    }
    const auto available = le32(buffer.data() + 1024 % block_size_ + 12);
    if (available < length)
    {
        return io_status(Status::io_error("invalid ext4 free count"));
    }
    return true;
}

Status Ext4FileSystem::place_small()
{
    const auto count = delayed_.count;
    if (!count)
    {
        return {};
    }
    const auto first = delayed_.first;
    const u32 group = (first - first_data_) / blocks_per_group_;
    const auto& layout = group_layout_[group];
    Block bitmap;
    if (auto status = read_block(layout.block_bitmap, bitmap); !status)
    {
        return status;
    }
    Block descriptor;
    if (auto status = read_block(descriptor_block(group), descriptor); !status)
    {
        return status;
    }
    const BitmapChecksum checksum(descriptor.data() + descriptor_offset(group), false, desc_size_, metadata_csum_);
    if (auto status = checksum.verify(csum_seed_, bitmap.data(), blocks_per_group_ / 8); !status)
    {
        return status;
    }
    for (u32 i = 0; i < count; ++i)
    {
        const u32 bit = first + i - layout.begin;
        const auto mask = std::byte(1u << (bit % 8));
        if ((bitmap[bit / 8] & mask) != std::byte{})
        {
            return Status::io_error("lost ext4 delayed reservation");
        }
        bitmap[bit / 8] |= mask;
    }
    if (auto status = write_block(layout.block_bitmap, bitmap); !status)
    {
        return status;
    }
    if (auto status = update_group(group, false, &bitmap, -static_cast<int>(count), false, 0); !status)
    {
        return status;
    }
    for (u32 i = 0; i < count; ++i)
    {
        const auto ino = delayed_.files[i];
        auto current = inode(ino);
        if (!current)
        {
            return current.status();
        }
        auto* p = current.value().data();
        if (le16(p + 42) || le16(p + 46) || !le32(p + 4) || le32(p + 4) > block_size_)
        {
            return Status::io_error("changed ext4 delayed inode");
        }
        put_le16(p + 42, 1);
        put_le32(p + 52, 0);
        put_le16(p + 56, 1);
        put_le16(p + 58, 0);
        put_le32(p + 60, first + i);
        put_le32(p + 28, block_size_ / 512);
        if (auto status = save_inode(ino, current.value()); !status)
        {
            return status;
        }
    }
    // Delayed placement bypasses allocate(), but exposes fresh blocks too.
    batch_allocated_ = true;
    OK_PATH_COUNT(allocation_runs);
    next_block_ = first + count;
    delayed_.count = delayed_.capacity = 0;
    return {};
}

Status Ext4FileSystem::update_group(
    u32 group,
    bool is_inode,
    const Block* bitmap,
    int delta,
    bool directory,
    u32 used_index
)
{
    if (group >= groups_ || (delta != -1 && delta != 1 && (is_inode || delta >= 0 || delta < -64)))
    {
        return io_status(Status::io_error("invalid ext4 metadata"));
    }
    Block buffer;
    if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
    {
        return status;
    }
    auto* d = buffer.data() + descriptor_offset(group);
    const usize field = is_inode ? 14 : 12;
    const auto value = static_cast<int>(le16(d + field)) + delta;
    const auto limit = is_inode ? inodes_per_group_ : group_layout_[group].end - group_layout_[group].begin;
    if (value < 0 || static_cast<u32>(value) > limit)
    {
        return io_status(Status::io_error("invalid ext4 metadata"));
    }
    put_le16(d + field, static_cast<u16>(value));
    if (is_inode && directory)
    {
        const auto directories = static_cast<int>(le16(d + 16)) - delta;
        if (directories < 0 || static_cast<u32>(directories) > inodes_per_group_)
        {
            return io_status(Status::io_error("invalid ext4 metadata"));
        }
        put_le16(d + 16, static_cast<u16>(directories));
    }
    if (is_inode && delta < 0 && uninit_groups_)
    {
        const u32 unused = le16(d + 28);
        if (used_index >= inodes_per_group_ - unused)
        {
            put_le16(d + 28, static_cast<u16>(inodes_per_group_ - used_index - 1));
        }
    }
    if (metadata_csum_ && bitmap)
    {
        put_bitmap_checksum(d, is_inode, bitmap->data());
    }
    if (auto status = write_block(descriptor_block(group), buffer); !status.ok())
    {
        return status;
    }
    Block super;
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    auto* s = super.data() + 1024 % block_size_;
    const usize superfield = is_inode ? 16 : 12;
    const auto old = le32(s + superfield);
    if ((delta < 0 && old < static_cast<u32>(-delta)) || (delta > 0 && old == ~u32{0}))
    {
        return io_status(Status::io_error("invalid ext4 metadata"));
    }
    put_le32(s + superfield, delta < 0 ? old - static_cast<u32>(-delta) : old + 1);
    return write_block(1024 / block_size_, super);
}

u16 Ext4FileSystem::group_checksum(u32 group, const std::byte* d) const
{
    return metadata_csum_ ? descriptor_checksum(csum_seed_, group, d, desc_size_)
                          : gdt_checksum(uuid_.data(), group, d, desc_size_);
}

void Ext4FileSystem::put_bitmap_checksum(std::byte* d, bool is_inode, const std::byte* bitmap) const
{
    const u32 crc = bitmap_checksum(csum_seed_, bitmap, (is_inode ? inodes_per_group_ : blocks_per_group_) / 8);
    put_le16(d + (is_inode ? 0x1a : 0x18), static_cast<u16>(crc));
    if (desc_size_ >= 64)
    {
        put_le16(d + (is_inode ? 0x3a : 0x38), static_cast<u16>(crc >> 16));
    }
}

Status Ext4FileSystem::sync_free_counts()
{
    Block buffer{};
    u32 blocks = 0, inodes = 0;
    for (u32 group = 0; group < groups_; ++group)
    {
        if (!descriptor_offset(group))
        {
            if (auto status = read_block(descriptor_block(group), buffer); !status.ok())
            {
                return status;
            }
        }
        blocks += le16(buffer.data() + descriptor_offset(group) + 12);
        inodes += le16(buffer.data() + descriptor_offset(group) + 14);
    }
    Block super{};
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    auto* s = super.data() + 1024 % block_size_;
    if (le32(s + 12) == blocks && le32(s + 16) == inodes)
    {
        return Status::success();
    }
    if (auto status = journal_reserve(1); !status)
    {
        return status;
    }
    put_le32(s + 12, blocks);
    put_le32(s + 16, inodes);
    if (auto status = write_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    return journal_quiesce();
}

// First allocation from an uninitialised group: build its bitmap as mke2fs
// would (group metadata in use, padding set) and clear the flag.
Status Ext4FileSystem::initialize_group(u32 group, bool is_inode)
{
    Block descriptors{};
    if (auto status = read_block(descriptor_block(group), descriptors); !status.ok())
    {
        return status;
    }
    auto* d = descriptors.data() + descriptor_offset(group);
    u16 flags = le16(d + 18);
    Block bitmap{};
    const auto set = [&](u32 bit) { bitmap[bit / 8] |= std::byte(1u << (bit % 8)); };
    const auto& layout = group_layout_[group];
    if (is_inode)
    {
        for (u32 bit = inodes_per_group_; bit < block_size_ * 8; ++bit)
        {
            set(bit);
        }
        flags = static_cast<u16>(flags & ~1u);
    }
    else
    {
        const auto mark = [&](u32 block, u32 count)
        {
            for (u32 i = 0; i < count; ++i)
            {
                if (block + i >= layout.begin && block + i < layout.end)
                {
                    set(block + i - layout.begin);
                }
            }
        };
        if (layout.superblock)
        {
            mark(layout.begin, 1 + desc_blocks_ + reserved_gdt_);
        }
        for (u32 other = 0; other < groups_; ++other)
        {
            const auto& meta = group_layout_[other];
            mark(meta.block_bitmap, 1);
            mark(meta.inode_bitmap, 1);
            mark(meta.table, meta.table_blocks);
        }
        u32 free = 0;
        for (u32 bit = 0; bit < layout.end - layout.begin; ++bit)
        {
            if (!(std::to_integer<u8>(bitmap[bit / 8]) & (1u << (bit % 8))))
            {
                ++free;
            }
        }
        for (u32 bit = layout.end - layout.begin; bit < block_size_ * 8; ++bit)
        {
            set(bit);
        }
        if (free != le16(d + 12))
        {
            return io_status(Status::io_error("ext4 uninitialised group free count mismatch"));
        }
        flags = static_cast<u16>(flags & ~2u);
    }
    put_le16(d + 18, flags);
    if (auto status = write_block(is_inode ? layout.inode_bitmap : layout.block_bitmap, bitmap); !status.ok())
    {
        return status;
    }
    if (metadata_csum_)
    {
        put_bitmap_checksum(d, is_inode, bitmap.data());
    }
    return write_block(descriptor_block(group), descriptors);
}

Result<bool> Ext4FileSystem::committed_free(u32 group, u32 bit)
{
    // Without a free, no committed owner can have lost its bit, even after undo.
    if (!batch_freed_)
    {
        return true;
    }
    const auto bitmap = group_layout_[group].block_bitmap;
    if (transaction_slot(bitmap) >= transaction_count_)
    {
        return true;
    }
    Block home{};
    if (auto status = io_status(device_->read_blocks(
            static_cast<u64>(descriptor_block(group)) * (block_size_ / 512),
            {home.data(), block_size_}
        ));
        !status)
    {
        return status;
    }
    if (le16(home.data() + descriptor_offset(group) + 18) & 2u)
    {
        return true;
    }
    if (auto status =
            io_status(device_->read_blocks(static_cast<u64>(bitmap) * (block_size_ / 512), {home.data(), block_size_}));
        !status)
    {
        return status;
    }
    return !(std::to_integer<u8>(home[bit / 8]) & (1u << (bit % 8)));
}

// The ext4 orphan list: s_last_orphan heads a chain linked through i_dtime.
Status Ext4FileSystem::orphan_add(u32 ino, Inode& record)
{
    Block super;
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    auto* s = super.data() + 1024 % block_size_;
    if (le32(s + 232) == ino)
    {
        return Status::success();
    }
    put_le32(record.data() + 20, le32(s + 232));
    put_le32(s + 232, ino);
    return write_block(1024 / block_size_, super);
}

Status Ext4FileSystem::orphan_remove(u32 ino, const Inode& victim)
{
    Block super;
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    auto* s = super.data() + 1024 % block_size_;
    const u32 after = le32(victim.data() + 20);
    u32 current = le32(s + 232);
    if (current == ino)
    {
        put_le32(s + 232, after);
        return write_block(1024 / block_size_, super);
    }
    for (u32 steps = 0; current && steps < inodes_; ++steps)
    {
        if (current < first_inode_ || current > inodes_)
        {
            return io_status(Status::io_error("ext4 orphan chain leaves the inode table"));
        }
        auto record = inode(current);
        if (!record)
        {
            return record.status();
        }
        if (le32(record.value().data() + 20) == ino)
        {
            put_le32(record.value().data() + 20, after);
            return save_inode(current, record.value());
        }
        current = le32(record.value().data() + 20);
    }
    return Status::success(); // Not on the list.
}

Status Ext4FileSystem::release_inode(u32 ino, Inode& record)
{
    const auto type = le16(record.data()) & mode_type_mask;
    if (le16(record.data() + 26))
    {
        // Resume a linked truncate from the committed size without a new timestamp.
        // Only retire a recovery record after completing the recorded shrink.
        if (type != mode_regular)
        {
            return Status::unsupported("ext4 linked orphan is not a regular file");
        }
        if (auto status = writable(record, true); !status)
        {
            return status;
        }
        if (!is_inline(record))
        {
            const u64 size = le32(record.data() + 4);
            if (auto status = extent_truncate(ino, record, static_cast<u32>((size + block_size_ - 1) / block_size_));
                !status)
            {
                return status;
            }
        }
        if (auto status = orphan_remove(ino, record); !status)
        {
            return status;
        }
        put_le32(record.data() + 20, 0);
        return save_inode(ino, record);
    }
    const bool directory = type == mode_directory;
    if (type == mode_symlink)
    {
        if (auto status = writable(record); !status.ok())
        {
            return status;
        }
        auto block = symlink_block(record);
        if (!block)
        {
            return block.status();
        }
        if (block.value())
        {
            if (auto status = free_number(block.value(), false); !status.ok())
            {
                return status;
            }
        }
    }
    else
    {
        if (auto status = writable(record, !mounted_ && type == mode_regular); !status.ok())
        {
            return status;
        }
        // An inline inode and a special inode own no data blocks.
        if (!is_inline(record) && type != mode_socket && type != mode_fifo)
        {
            if (auto status = extent_truncate(ino, record, 0); !status)
            {
                return status;
            }
        }
    }
    if (auto status = orphan_remove(ino, record); !status)
    {
        return status;
    }
    if (const u32 attribute = le32(record.data() + 104))
    {
        if (auto status = attribute_release(attribute); !status)
        {
            return status;
        }
    }
    record = {};
    if (auto status = save_inode(ino, record); !status.ok())
    {
        return status;
    }
    return free_number(ino, true, directory);
}

// An EA block: magic 0xea020000, h_refcount at 4, h_checksum at 0x10
// (crc32c(seed, le64 block, block with the field zeroed)) under metadata_csum.
Status Ext4FileSystem::attribute_release(u32 block)
{
    Block data{};
    if (auto status = read_block(block, data); !status.ok())
    {
        return status;
    }
    const auto checksum = [&]
    {
        u32 crc = crc32c_le32(crc32c_le32(csum_seed_, block), 0);
        crc = crc32c(crc, data.data(), 0x10);
        crc = crc32c_zeros(crc, 4);
        return crc32c(crc, data.data() + 0x14, block_size_ - 0x14);
    };
    if (le32(data.data()) != 0xea020000u || !le32(data.data() + 4)
        || (metadata_csum_ && checksum() != le32(data.data() + 0x10)))
    {
        return io_status(Status::io_error("ext4 extended-attribute block is corrupt"));
    }
    const u32 references = le32(data.data() + 4);
    if (references == 1)
    {
        return free_number(block, false);
    }
    put_le32(data.data() + 4, references - 1);
    if (metadata_csum_)
    {
        put_le32(data.data() + 0x10, checksum());
    }
    return write_block(block, data);
}

// The orphan file: per block, (block_size - 8) / 4 le32 inode numbers, then
// ob_magic and ob_checksum = crc32c(crc32c(seed, le32 ino, le32 generation),
// le64 physical block, the entries) under metadata_csum.
Status Ext4FileSystem::reclaim_orphan_file()
{
    if (!orphan_file_)
    {
        return Status::success();
    }
    auto file = inode(orphan_file_);
    if (!file)
    {
        return file.status();
    }
    const auto& record = file.value();
    if ((le16(record.data()) & mode_type_mask) != mode_regular || !(le32(record.data() + 32) & extents_flag))
    {
        return io_status(Status::io_error("ext4 orphan file is not an extent file"));
    }
    const u32 seed = crc32c_le32(crc32c_le32(csum_seed_, orphan_file_), le32(record.data() + 100));
    const u32 per = (block_size_ - 8) / 4;
    const u32 blocks = le32(record.data() + 4) / block_size_;
    Block data{};
    for (u32 logical = 0; logical < blocks; ++logical)
    {
        auto physical = map(record, logical, orphan_file_);
        if (!physical)
        {
            return physical.status();
        }
        if (!physical.value())
        {
            return io_status(Status::io_error("ext4 orphan file has a hole"));
        }
        if (auto status = read_block(physical.value(), data); !status.ok())
        {
            return status;
        }
        const auto checksum = [&]
        { return crc32c(crc32c_le32(crc32c_le32(seed, physical.value()), 0), data.data(), per * 4); };
        if (le32(data.data() + block_size_ - 8) != orphan_block_magic
            || (metadata_csum_ && checksum() != le32(data.data() + block_size_ - 4)))
        {
            return io_status(Status::io_error("ext4 orphan file block is corrupt"));
        }
        for (u32 slot = 0; slot < per; ++slot)
        {
            const u32 ino = le32(data.data() + slot * 4);
            if (!ino)
            {
                continue;
            }
            if (ino < first_inode_ || ino > inodes_)
            {
                return io_status(Status::io_error("ext4 orphan file entry leaves the inode table"));
            }
            if (auto status = journal_reserve(credits::truncate); !status)
            {
                return status;
            }
            auto victim = inode(ino);
            if (!victim)
            {
                return victim.status();
            }
            if (auto status = release_inode(ino, victim.value()); !status)
            {
                return status;
            }
            put_le32(data.data() + slot * 4, 0);
            // Retire this slot atomically with its victim before starting another.
            if (metadata_csum_)
            {
                put_le32(data.data() + block_size_ - 4, checksum());
            }
            if (auto status = write_block(physical.value(), data); !status)
            {
                return status;
            }
            if (auto status = journal_commit(); !status)
            {
                return status;
            }
            ++report_.reclaimed_orphans;
        }
    }
    Block super{};
    if (auto status = read_block(1024 / block_size_, super); !status.ok())
    {
        return status;
    }
    auto* s = super.data() + 1024 % block_size_;
    if (le32(s + 100) & ro_orphan_present)
    {
        if (auto status = journal_reserve(1); !status)
        {
            return status;
        }
        put_le32(s + 100, le32(s + 100) & ~ro_orphan_present);
        if (auto status = write_block(1024 / block_size_, super); !status.ok())
        {
            return status;
        }
        if (auto status = journal_commit(); !status)
        {
            return status;
        }
    }
    return Status::success();
}

Status Ext4FileSystem::reclaim_orphans()
{
    for (u32 steps = 0; steps <= inodes_; ++steps)
    {
        Block super{};
        if (auto status = read_block(1024 / block_size_, super); !status.ok())
        {
            return status;
        }
        auto* s = super.data() + 1024 % block_size_;
        const u32 head = le32(s + 232);
        if (!head)
        {
            return Status::success();
        }
        if (head < first_inode_ || head > inodes_)
        {
            return io_status(Status::io_error("ext4 orphan chain leaves the inode table"));
        }
        auto record = inode(head);
        if (!record)
        {
            return record.status();
        }
        if (auto status = journal_reserve(credits::truncate); !status)
        {
            return status;
        }
        if (auto status = release_inode(head, record.value()); !status)
        {
            return status;
        }
        ++report_.reclaimed_orphans;
        if (auto status = journal_commit(); !status)
        {
            return status;
        }
    }
    return io_status(Status::io_error("ext4 orphan chain does not terminate"));
}

} // namespace ok::fs
