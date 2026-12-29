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
    usize ahead
)
{
    OK_PATH_COUNT(file_lookups);
    if (auto found = node.cache_.lookup(index); found)
    {
        return found;
    }
    if (report_.dirty_pages && cache_pressure())
    {
        OK_PATH_COUNT(pressure_drains);
        if (auto status = cache_reclaim(); !status)
        {
            return status;
        }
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
            u32 run{};
            auto physical = map(inode, static_cast<u32>(logical), ino, false, &run);
            if (!physical)
            {
                return failed_fill(physical.status());
            }
            if (!physical.value())
            {
                continue;
            }
            // Stay inside one checked, initialized extent. Staged images
            // (including a journalled truncate tail) take precedence.
            if (!k && (queue_ || ahead) && run >= per && (!queue_ || limits_.bytes >= page_bytes))
            {
                usize pages{};
                while (pages <= ahead && (pages + 1) * per <= run && (index + pages + 1) * page_bytes <= size)
                {
                    bool staged{};
                    for (u32 j = 0; j < per; ++j)
                    {
                        if (transaction_slot(physical.value() + pages * per + j) < transaction_count_)
                        {
                            staged = true;
                            break;
                        }
                    }
                    if (staged)
                    {
                        break;
                    }
                    ++pages;
                }
                if (pages)
                {
                    auto status = fill_run(node, index, bytes_of(frame.value()), physical.value(), pages);
                    if (!status)
                    {
                        return failed_fill(status);
                    }
                    break;
                }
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

Status Ext4FileSystem::fill_run(Ext4Node& node, u64 index, std::byte* first, u32 physical, usize pages)
{
    // The provider holds off reclaim until all borrowed frames are retired.
    auto& batch = checkpoint_.batch;
    batch.reset();
    auto& frames = cache_memory_->frames();
    usize admitted{};
    for (; admitted < pages; ++admitted)
    {
        auto* bytes = first;
        if (admitted)
        {
            if (cache_account_.used() >= cache_account_.limit() || node.cache_.lookup(index + admitted)
                || frames.free_frames() <= cache_memory_->objects().reserve_frames() + frames.total_frames() / 32 + 1)
            {
                break;
            }
            auto page = node.cache_.obtain(index + admitted);
            if (!page)
            {
                break;
            }
            bytes = bytes_of(page.value());
        }
        const auto sector = static_cast<u64>(physical) * (block_size_ / 512) + admitted * (page_bytes / 512);
        if (queue_)
        {
            if (auto status = batch.add({driver::BlockTransfer::Kind::read, sector, {bytes, page_bytes}}); !status)
            {
                return status;
            }
        }
        else
        {
            // A legacy device may accept only one filesystem block.
            for (usize offset = 0; offset < page_bytes; offset += block_size_)
            {
                if (auto status = device_->read_blocks(sector + offset / 512, {bytes + offset, block_size_}); !status)
                {
                    return admitted ? node.cache_.discard_fill(index + admitted) : io_status(status);
                }
            }
            if (admitted)
            {
                if (auto status = node.cache_.mark_uptodate(index + admitted); !status)
                {
                    return status;
                }
            }
        }
    }
    if (queue_)
    {
        static_cast<void>(batch.drain(*queue_));
        for (usize i = 1; i < admitted; ++i)
        {
            auto status = batch.result(i) ? node.cache_.mark_uptodate(index + i) : node.cache_.discard_fill(index + i);
            if (!status)
            {
                return io_status(status);
            }
        }
        return io_status(batch.result(0));
    }
    return {};
}

void Ext4Node::observe(u32 page)
{
    if (page != last_page_)
    {
        const bool sequential = page && page - 1 == last_page_;
        const usize next = sequential ? 2 * ahead_ + 1 : 0;
        ahead_ = next < block::Batch::capacity ? next : block::Batch::capacity - 1;
        last_page_ = page;
    }
}

bool Ext4FileSystem::resident(Ext4Node& node, usize offset, std::span<std::byte> out)
{
    if (out.size() <= positioned_bytes && node.cache_.read_resident(offset, out))
    {
        const auto last = (offset + out.size() - 1) / page_bytes;
        for (auto page = offset / page_bytes; page <= last; ++page)
        {
            node.observe(static_cast<u32>(page));
        }
        return true;
    }
    return false;
}

Status Ext4FileSystem::cache_read(Ext4Node& node, u32 ino, const Inode& inode, usize offset, std::span<std::byte> out)
{
    if (resident(node, offset, out))
    {
        return {};
    }
    for (usize done = 0; done < out.size();)
    {
        const usize position = offset + done;
        const auto page = static_cast<u32>(position / page_bytes);
        node.observe(page);
        auto frame = cache_page(node, ino, inode, page, node.ahead_);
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
    // An overwrite in one checked extent needs neither allocation nor
    // intermediate inode saves. Cold and sparse writes keep prefix accounting.
    if (!transfer && in.size() <= positioned_bytes && offset + in.size() <= le32(inode.data() + 4))
    {
        u32 run{};
        auto block = map(inode, static_cast<u32>(offset / block_size_), ino, false, &run);
        if (!block)
        {
            return block.status();
        }
        if (block.value() && u64{run} * block_size_ >= offset % block_size_ + in.size())
        {
            auto copied = node.cache_.overwrite_resident(offset, in);
            if (copied)
            {
                node.cache_dirty_ = true;
                report_.dirty_pages += static_cast<u32>(copied.value());
                if (maintained())
                {
                    if (auto status = save_inode(ino, inode); !status)
                    {
                        return io_status(status);
                    }
                }
                else if (io_ino_ != ino)
                {
                    io_record_ = inode;
                    io_ino_ = ino;
                }
                undo_checkpoint();
                if (prefix)
                {
                    prefix->observe(report_.commits);
                    prefix->accepted = in.size();
                }
                if (mapped::operations)
                {
                    mapped::operations->written(node, offset, in);
                }
                return {};
            }
            if (copied.status().code() != StatusCode::not_found)
            {
                return io_status(copied.status());
            }
        }
    }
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
        auto frame = cache_page(node, ino, inode, index);
        if (!frame)
        {
            return frame.status();
        }
        bool deferred{};
        if (!done && !offset && size <= page_bytes && !le32(inode.data() + 4))
        {
            auto reserve = reserve_small(ino, inode);
            if (!reserve)
            {
                return reserve.status();
            }
            deferred = reserve.value();
        }
        // Staged writes can cross a checkpoint between pages. A saved
        // inode records the accepted prefix even on an in-place overwrite.
        bool save = !transfer || deferred || maintained() || position + length > le32(inode.data() + 4);
        for (u32 logical = first; !deferred && logical <= last; ++logical)
        {
            u32 reservation{};
            auto mapped = map(inode, logical, ino, false, nullptr, &reservation);
            if (!mapped)
            {
                return mapped.status();
            }
            if (mapped.value())
            {
                continue;
            }
            save = true;
            if (reservation)
            {
                if (auto status = extent_punch(ino, inode, logical, logical + 1, reservation); !status)
                {
                    return status;
                }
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
            return io_status(dirty.status());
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
        if (save)
        {
            if (auto status = save_inode(ino, inode, true); !status.ok())
            {
                return status;
            }
        }
        else if (io_ino_ != ino)
        {
            io_record_ = inode;
            io_ino_ = ino;
        }
        if (deferred)
        {
            OK_PATH_COUNT(delayed_files);
            delayed_.files[delayed_.count++] = ino;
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
    auto& state = checkpoint_;
    auto& cursor = state.cursor;
    const u32 per = page_bytes / block_size_;
    const u64 size = le32(inode.data() + 4);
    state.count = state.pages = state.blocks = 0;
    const usize max_bytes = queue_ ? limits_.bytes : block_size_;
    const usize max_runs = queue_ ? state.writes.size() : 1;
    for (;;)
    {
        auto next = node.cache_.next_dirty(cursor.page);
        if (!next)
        {
            break;
        }
        const u64 index = cursor.page = next.value();
        auto frame = node.cache_.lookup(index);
        if (!frame)
        {
            return frame.status();
        }
        const u8 submitted = fresh_only ? 0 : node.cache_.submitted_blocks(index);
        for (auto& k = cursor.block; k < per; ++k)
        {
            if (submitted & (1u << k))
            {
                continue;
            }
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
                    return state.count ? WritebackStep::write : WritebackStep::skipped;
                }
            }
            const auto sector = static_cast<u64>(physical.value()) * (block_size_ / 512);
            auto* last = state.count ? &state.writes[state.count - 1] : nullptr;
            const bool merge = last && last->first_block + last->bytes.size() / 512 == sector
                               && last->bytes.size() <= max_bytes - block_size_;
            if (state.blocks * block_size_ == state.data.size() || (!merge && state.count == max_runs))
            {
                return WritebackStep::write;
            }
            if (auto status = check_data_write(physical.value()); !status)
            {
                return status;
            }
            // A single submission borrows the dirty frame until completion.
            // Tagged runs need contiguous storage across independent frames.
            const auto* bytes = bytes_of(frame.value()) + k * block_size_;
            if (queue_)
            {
                auto* copy = state.data.data() + state.blocks * block_size_;
                bulk::copy(copy, bytes, block_size_);
                bytes = copy;
            }
            if (merge)
            {
                last->bytes = {last->bytes.data(), last->bytes.size() + block_size_};
            }
            else
            {
                state.writes[state.count++] = {sector, {bytes, block_size_}};
            }
            if (fresh_only)
            {
                if (!state.pages || state.completed[state.pages - 1] != index)
                {
                    state.completed[state.pages] = index;
                    state.masks[state.pages++] = 0;
                }
                state.masks[state.pages - 1] |= static_cast<u8>(1u << k);
            }
            ++state.blocks;
            if (!queue_ && k + 1 < per)
            {
                ++k;
                return WritebackStep::write;
            }
        }
        cursor.block = 0;
        cursor.page = index + 1;
        if (!fresh_only)
        {
            state.completed[state.pages++] = index;
        }
        if (state.pages == state.completed.size() || state.blocks * block_size_ == state.data.size()
            || (!queue_ && state.count))
        {
            if (state.count)
            {
                return WritebackStep::write;
            }
            if (auto status = complete_writeback(fresh_only); !status)
            {
                return status;
            }
            state.pages = 0;
        }
    }
    if (state.count)
    {
        return WritebackStep::write;
    }
    if (auto status = complete_writeback(fresh_only); !status)
    {
        return status;
    }
    if (!fresh_only)
    {
        node.cache_dirty_ = false;
    }
    return WritebackStep::done;
}

Status Ext4FileSystem::complete_writeback(bool ordered)
{
    auto& state = checkpoint_;
    auto& cache = nodes_[state.cursor.node].cache_;
    for (usize i = 0; i < state.pages; ++i)
    {
        const auto page = state.completed[i];
        if (auto status = ordered ? cache.mark_submitted(page, state.masks[i]) : cache.mark_clean(page); !status)
        {
            return status;
        }
        if (!ordered)
        {
            if (report_.dirty_pages)
            {
                --report_.dirty_pages;
            }
            ++report_.written_back_pages;
        }
    }
    if (!report_.dirty_pages)
    {
        nodes_[state.cursor.node].cache_dirty_ = false;
    }
    write_sequence_ += state.blocks;
    return {};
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
    node.last_page_ = ~u32{0};
    node.ahead_ = 0;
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
    auto frame = cache_page(node, ino, inode, index);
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

bool Ext4FileSystem::cache_pressure() const
{
    const auto& frames = cache_memory_->frames();
    return cache_account_.used() >= cache_account_.limit()
           || frames.free_frames() <= cache_memory_->objects().reserve_frames() + frames.total_frames() / 32 + 1;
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
    if (auto status = evict(); !status || (evicted && evicted * 8 >= cache_account_.limit()))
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
