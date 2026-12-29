// Durable ext4 profile: write-back of file data through per-node
// FilePageCache pages (D9).
//
// A page holds 4 KiB of one regular file and is always uptodate while
// cached: it is filled from disk (holes and bytes past EOF as zeros) when it
// enters the cache. A write allocates the blocks it covers inside the running
// transaction, then copies its bytes into the page and marks it dirty; the
// disk is not written. Dirty pages go home:
//   - at every commit (sync, fsync, batch size or age, journal and dirty-page
//     pressure): blocks the batch allocated go home before the commit block
//     (ordered mode); overwrites of blocks committed earlier go home after it,
//     so a crash never pairs new data with metadata older than its write;
//   - when nothing is staged (overwrites only): directly, on sync and fsync;
//   - when the page account is exhausted (then clean pages are evicted) and
//     before a truncation drops pages, through the same commit.
// A page's blocks past EOF and its holes are never written. A failed
// write-back quarantines the mount. A counted write still reports the
// prefix that earlier checkpoints made durable.

#include "ext4/credits.hpp"
#include "mapped_file.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/fs/ext4/layout.hpp"
#include "path_metrics.hpp"

#include <new>

namespace ok::fs
{
namespace
{
constexpr usize page_bytes = 4096;

u32 le32(const std::byte* p)
{
    return std::to_integer<u32>(p[0]) | (std::to_integer<u32>(p[1]) << 8) | (std::to_integer<u32>(p[2]) << 16)
           | (std::to_integer<u32>(p[3]) << 24);
}

std::byte* bytes_of(const memory::PhysicalFrame& frame)
{
    return reinterpret_cast<std::byte*>(frame.address);
}

} // namespace

Status Ext4FileSystem::cache_bind(memory::MemoryManager* memory, u32 pages)
{
    if (!memory || !pages)
    {
        return Status::invalid_argument("ext4 page cache binding");
    }
    if (memory->frames().page_size() != page_bytes)
    {
        return Status::unsupported("ext4 write-back requires 4 KiB pages");
    }
    cache_account_.~ChargeAccount();
    ::new (&cache_account_) memory::ChargeAccount(pages);
    for (usize i = 0; i < nodes_.size(); ++i)
    {
        auto& node = nodes_[i];
        if (!node.cache_.bound())
        {
            if (auto status = node.cache_.bind(*memory, cache_account_, &cache_busy_); !status)
            {
                return status;
            }
        }
    }
    cache_memory_ = memory;
    static constexpr mapped::Provider provider{
        Ext4Node::sole_reference,
        Ext4Node::mapped_data_lost,
        Ext4Node::check_mapping_write,
        Ext4Node::transfer
    };
    mapped::provider = &provider;
    return Status::success();
}

Result<memory::PhysicalFrame> Ext4FileSystem::cache_page(
    Ext4Node& node,
    u32 ino,
    const Inode& inode,
    u64 index,
    bool fill
)
{
    OK_PATH_COUNT(file_lookups);
    if (auto found = node.cache_.lookup(index); found)
    {
        return found;
    }
    auto frame = node.cache_.obtain(index);
    if (!frame && frame.status().code() == StatusCode::no_memory)
    {
        // Return speculative metadata before forcing file write-back.
        if (auto status = nodes_[0].cache_.clear(); !status)
        {
            return status;
        }
        frame = node.cache_.obtain(index);
    }
    if (!frame && frame.status().code() == StatusCode::no_memory)
    {
        if (auto status = cache_reclaim(); !status)
        {
            return status;
        }
        frame = node.cache_.obtain(index);
    }
    if (!frame)
    {
        return frame.status();
    }
    const auto failed_fill = [&](Status status)
    {
        // The new frame is indexed but still clean. Preserve dirty siblings.
        auto evicted = node.cache_.evict_clean();
        return evicted ? status : io_status(evicted.status());
    };
    if (fill)
    {
        const u32 per = page_bytes / block_size_;
        const u64 size = le32(inode.data() + 4);
        Block block{};
        for (u32 k = 0; k < per; ++k)
        {
            const u64 logical = index * per + k;
            if (logical * block_size_ >= size)
            {
                break;
            }
            auto physical = map(inode, static_cast<u32>(logical), ino);
            if (!physical)
            {
                return failed_fill(physical.status());
            }
            if (!physical.value())
            {
                continue;
            }
            if (auto status = read_block(physical.value(), block); !status.ok())
            {
                return failed_fill(status);
            }
            bulk::copy(bytes_of(frame.value()) + k * block_size_, block.data(), block_size_);
        }
    }
    if (auto status = node.cache_.mark_uptodate(index); !status)
    {
        return failed_fill(status);
    }
    return frame;
}

Status Ext4FileSystem::cache_read(Ext4Node& node, u32 ino, const Inode& inode, usize offset, std::span<std::byte> out)
{
    for (usize done = 0; done < out.size();)
    {
        const usize position = offset + done;
        auto frame = cache_page(node, ino, inode, position / page_bytes, true);
        if (!frame)
        {
            return frame.status();
        }
        const usize within = position % page_bytes;
        usize length = page_bytes - within;
        if (length > out.size() - done)
        {
            length = out.size() - done;
        }
        OK_PATH_COUNT(staged_copies);
        bulk::copy(out.data() + done, bytes_of(frame.value()) + within, length);
        done += length;
    }
    return Status::success();
}

// Page by page: the page's missing blocks are allocated in the batch first,
// then its bytes are copied in. A completed page stays even if a later page
// fails (a short write); the failing page's allocations are undone.
Status Ext4FileSystem::cache_write(
    Ext4Node& node,
    u32 ino,
    Inode& inode,
    usize offset,
    std::span<const std::byte> in,
    Ext4Node::WritePrefix* prefix
)
{
    auto* transfer = prefix ? prefix->transfer : nullptr;
    const usize size = transfer ? transfer->size : in.size();
    for (usize done = 0; done < size;)
    {
        const usize position = offset + done;
        const u64 index = position / page_bytes;
        const usize within = position % page_bytes;
        usize length = page_bytes - within;
        if (length > size - done)
        {
            length = size - done;
        }
        // A commit here exposes nothing of this page yet: reserve room for
        // all of its allocations before the first one.
        const u32 first = static_cast<u32>(position / block_size_);
        const u32 last = static_cast<u32>((position + length - 1) / block_size_);
        const u32 allocations = 4 * (last - first + 1);
        if (auto status = journal_reserve(ext4_detail::credits::write(page_bytes / block_size_), allocations); !status)
        {
            return status;
        }
        auto frame = cache_page(node, ino, inode, index, true);
        if (!frame)
        {
            return frame.status();
        }
        for (u32 logical = first; logical <= last; ++logical)
        {
            auto mapped = map(inode, logical, ino);
            if (!mapped)
            {
                return mapped.status();
            }
            if (mapped.value())
            {
                continue;
            }
            auto allocation = allocate(false);
            if (!allocation)
            {
                return allocation.status();
            }
            if (auto status = extent_insert(ino, inode, logical, allocation.value()); !status.ok())
            {
                return status;
            }
        }
        std::span destination{bytes_of(frame.value()) + within, length};
        if (transfer)
        {
            if (!transfer->copy(transfer->context, destination))
            {
                return transfer->decline();
            }
            OK_PATH_COUNT(direct_copies);
        }
        else
        {
            OK_PATH_COUNT(staged_copies);
            bulk::copy(destination.data(), in.data() + done, length);
        }
        auto dirty = node.cache_.dirty_frame(frame.value());
        if (!dirty)
        {
            return dirty.status();
        }
        if (dirty.value())
        {
            ++report_.dirty_pages;
        }
        node.cache_dirty_ = true;
        done += length;
        if (offset + done > le32(inode.data() + 4))
        {
            const u32 size = static_cast<u32>(offset + done);
            inode[4] = std::byte(size);
            inode[5] = std::byte(size >> 8);
            inode[6] = std::byte(size >> 16);
            inode[7] = std::byte(size >> 24);
        }
        if (auto status = save_inode(ino, inode, true); !status.ok())
        {
            return status;
        }
        // This page is part of the batch now; only later pages can be undone.
        undo_checkpoint();
        if (prefix)
        {
            prefix->observe(report_.commits);
            prefix->accepted = done;
        }
        if (mapped::operations)
        {
            mapped::operations->written(node, position, destination);
        }
    }
    return Status::success();
}

Result<bool> Ext4FileSystem::allocated_in_batch(u32 block)
{
    auto& home = checkpoint_.bitmap;
    const u32 index = block - first_data_;
    const u32 group = index / blocks_per_group_, bit = index % blocks_per_group_;
    const auto bitmap = group_layout_[group].block_bitmap;
    if (transaction_slot(bitmap) >= transaction_count_)
    {
        return false;
    }
    // Home ownership is stable throughout this pass, before any checkpoint writes.
    if (home.group != group)
    {
        const auto read_home = [&](u32 number)
        {
            return io_status(
                device_->read_blocks(static_cast<u64>(number) * (block_size_ / 512), {home.data.data(), block_size_})
            );
        };
        if (auto status = read_home(descriptor_block(group)); !status)
        {
            return status;
        }
        home.uninitialized = (std::to_integer<u8>(home.data[descriptor_offset(group) + 18]) & 2u) != 0;
        if (!home.uninitialized)
        {
            if (auto status = read_home(bitmap); !status)
            {
                return status;
            }
        }
        home.group = group;
    }
    return home.uninitialized || !(std::to_integer<u8>(home.data[bit / 8]) & (1u << (bit % 8)));
}

Status Ext4FileSystem::data_flush(SyncTicket* ticket)
{
    if (transaction_count_)
    {
        return journal_commit(ticket);
    }
    return start_checkpoint(ticket, Phase::overwrites, false);
}

Result<Ext4FileSystem::WritebackStep> Ext4FileSystem::cache_writeback(
    Ext4Node& node,
    u32 ino,
    const Inode& inode,
    bool fresh_only
)
{
    auto& cursor = checkpoint_.cursor;
    const u32 per = page_bytes / block_size_;
    const u64 size = le32(inode.data() + 4);
    auto& from = cursor.page;
    for (;;)
    {
        auto next = node.cache_.next_dirty(from);
        if (!next)
        {
            break;
        }
        const u64 index = next.value();
        from = index;
        auto frame = node.cache_.lookup(index);
        if (!frame)
        {
            return frame.status();
        }
        const bool submitted = !fresh_only && node.cache_.submitted(index);
        for (auto& k = cursor.block; !submitted && k < per; ++k)
        {
            const u64 logical = index * per + k;
            if (logical * block_size_ >= size)
            {
                break;
            }
            OK_PATH_COUNT(writeback_maps);
            auto physical = map(inode, static_cast<u32>(logical), ino);
            if (!physical)
            {
                return physical.status();
            }
            if (!physical.value())
            {
                continue;
            }
            if (fresh_only)
            {
                auto fresh = allocated_in_batch(physical.value());
                if (!fresh)
                {
                    return fresh.status();
                }
                if (!fresh.value())
                {
                    ++k;
                    return WritebackStep::skipped;
                }
            }
            if (auto status = check_data_write(physical.value()); !status)
            {
                return status;
            }
            // The frozen mount excludes writers and the dirty bit excludes
            // reclaim until the driver returns ownership on completion.
            checkpoint_.writes[0] = {
                static_cast<u64>(physical.value()) * (block_size_ / 512),
                {bytes_of(frame.value()) + k * block_size_, block_size_}
            };
            return WritebackStep::write;
        }
        cursor.block = 0;
        if (fresh_only)
        {
            from = index + 1;
            continue;
        }
        if (auto status = node.cache_.mark_clean(index); !status)
        {
            return status;
        }
        if (report_.dirty_pages)
        {
            --report_.dirty_pages;
        }
        ++report_.written_back_pages;
        if (!report_.dirty_pages)
        {
            break;
        }
        from = index + 1;
    }
    if (!fresh_only)
    {
        node.cache_dirty_ = false;
    }
    return WritebackStep::done;
}

Result<Ext4FileSystem::WritebackStep> Ext4FileSystem::next_writeback(bool fresh_only)
{
    auto& cursor = checkpoint_.cursor;
    for (; report_.dirty_pages && cursor.node < nodes_.size(); ++cursor.node)
    {
        OK_PATH_COUNT(writeback_visits);
        auto& node = nodes_[cursor.node];
        if (!node.cache_dirty_ || !node.ino_)
        {
            continue;
        }
        if (failed_)
        {
            return Status::io_error("ext4 I/O failed; write-back is quarantined");
        }
        if (!cursor.loaded)
        {
            auto record = inode(node.ino_);
            if (!record)
            {
                return record.status();
            }
            cursor.inode = record.value();
            cursor.loaded = true;
        }
        auto step = cache_writeback(node, node.ino_, cursor.inode, fresh_only);
        if (!step || step.value() != WritebackStep::done)
        {
            return step;
        }
        cursor.loaded = false;
        cursor.page = 0;
    }
    return WritebackStep::done;
}

Status Ext4FileSystem::cache_truncate(Ext4Node& node, u32 ino, const Inode& inode, usize size)
{
    static_cast<void>(ino);
    static_cast<void>(inode);
    // Earlier operations commit before their pages can go home.
    if (node.cache_dirty_)
    {
        if (auto status = data_flush(); !status)
        {
            return status;
        }
    }
    return node.cache_.truncate(size / page_bytes);
}

Status Ext4FileSystem::cache_zero_tail(Ext4Node& node, u32 ino, const Inode& inode)
{
    const usize size = le32(inode.data() + 4);
    if (!(size % block_size_))
    {
        return Status::success();
    }
    // The extension that follows exposes these bytes: the zeros go home now,
    // before any commit (on disk they are past the old end, so this is safe
    // at once), as the written-through writer does.
    if (auto status = zero_tail(inode); !status.ok())
    {
        return status;
    }
    const u64 index = size / page_bytes;
    auto frame = cache_page(node, ino, inode, index, true);
    if (!frame)
    {
        return frame.status();
    }
    // Everything past EOF in this page reads as zeros from now on; the page
    // and the disk agree past EOF, so its dirty state is unchanged.
    bulk::fill(bytes_of(frame.value()) + size % page_bytes, 0, page_bytes - size % page_bytes);
    return Status::success();
}

void Ext4FileSystem::cache_drop(Ext4Node& node)
{
    if (!node.cache_.bound())
    {
        return;
    }
    const auto dirty = node.cache_.accounting().dirty;
    report_.dirty_pages = report_.dirty_pages > dirty ? static_cast<u32>(report_.dirty_pages - dirty) : 0;
    static_cast<void>(node.cache_.truncate(0));
    static_cast<void>(node.cache_.clear());
    node.cache_dirty_ = false;
}

Status Ext4FileSystem::cache_reclaim()
{
    usize evicted = 0;
    const auto evict = [&]() -> Status
    {
        for (usize i = 0; i < nodes_.size(); ++i)
        {
            auto& node = nodes_[i];
            if (node.cache_.bound())
            {
                auto pages = node.cache_.evict_clean();
                if (!pages)
                {
                    return pages.status();
                }
                evicted += pages.value();
            }
        }
        return Status::success();
    };
    // Clean pages equal their home blocks: a reader of more than the cache
    // holds drops them without a commit. Only a mostly dirty cache flushes.
    if (auto status = evict(); !status || evicted * 8 >= cache_account_.limit())
    {
        return status;
    }
    if (auto status = data_flush(); !status)
    {
        return status;
    }
    return evict();
}

} // namespace ok::fs
