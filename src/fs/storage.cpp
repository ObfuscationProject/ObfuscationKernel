#include "ok/fs/storage.hpp"

#include "ok/arch/bytes.hpp"
#include "ok/block/contention.hpp"

#include <cstddef>

namespace ok::fs
{
namespace
{

// Poll parked volumes outside the cache lock. Recheck the attachment
// and look up the entry again after every refusal.
template <typename Request>
Status cache_request(smp::SpinLock& lock, driver::BlockDevice* const& current, Request request)
{
    driver::BlockDevice* device{};
    return block::wait_out(
        [&]
        {
            smp::ScopedSpinLock guard(lock);
            if (!current)
            {
                return Status::not_initialized("block cache has no device");
            }
            if (device && current != device)
            {
                return Status::no_device();
            }
            device = current;
            return request();
        }
    );
}

u32 read_le32(std::span<const std::byte> bytes, usize offset)
{
    u32 value = 0;
    for (usize i = 0; i < 4; ++i)
    {
        value |= static_cast<u32>(std::to_integer<u8>(bytes[offset + i])) << (i * 8);
    }
    return value;
}

} // namespace

Status BlockCache::attach(driver::BlockDevice& device)
{
    smp::ScopedSpinLock guard(lock_);
    if (device.geometry().block_size != driver::block_sector_size)
    {
        return Status::unsupported("block cache requires 512-byte sectors");
    }
    device_ = &device;
    entries_ = {};
    stats_ = {};
    next_victim_ = 0;
    return Status::success();
}

BlockCacheStats BlockCache::stats() const
{
    smp::ScopedSpinLock guard(lock_);
    return stats_;
}

Status BlockCache::read_block(u64 block, std::span<std::byte> out)
{
    return cache_request(lock_, device_, [&] { return try_read_block(block, out); });
}

Status BlockCache::try_read_block(u64 block, std::span<std::byte> out)
{
    if (out.size() != driver::block_sector_size)
    {
        ++stats_.errors;
        return Status::invalid_argument("block cache reads exactly one sector");
    }
    const auto geometry = device_->geometry();
    if (block >= geometry.block_count)
    {
        ++stats_.read_requests;
        ++stats_.errors;
        return Status::invalid_argument("block read is out of range");
    }
    for (auto& entry : entries_)
    {
        if (entry.valid && entry.block == block)
        {
            ++stats_.read_requests;
            ++stats_.hits;
            stats_.bytes_read += out.size();
            bulk::copy(out.data(), entry.data.data(), out.size());
            return Status::success();
        }
    }
    auto& victim = entries_[next_victim_ % entries_.size()];
    // A failed device read may already have overwritten part of the buffer.
    victim.valid = false;
    const auto status = device_->read_blocks(block, victim.data);
    if (block::refused(status))
    {
        return status;
    }
    ++stats_.read_requests;
    ++stats_.misses;
    ++next_victim_;
    if (!status)
    {
        ++stats_.errors;
        return status;
    }
    ++stats_.device_reads;
    stats_.bytes_read += out.size();
    victim.valid = true;
    victim.block = block;
    bulk::copy(out.data(), victim.data.data(), out.size());
    return Status::success();
}

Status BlockCache::write_block(u64 block, std::span<const std::byte> in)
{
    return cache_request(lock_, device_, [&] { return try_write_block(block, in); });
}

Status BlockCache::try_write_block(u64 block, std::span<const std::byte> in)
{
    if (in.size() != driver::block_sector_size)
    {
        ++stats_.errors;
        return Status::invalid_argument("block cache writes exactly one sector");
    }
    const auto geometry = device_->geometry();
    if (block >= geometry.block_count)
    {
        ++stats_.write_requests;
        ++stats_.errors;
        return Status::invalid_argument("block write is out of range");
    }
    const auto status = device_->write_blocks(block, in);
    if (block::refused(status))
    {
        return status;
    }
    ++stats_.write_requests;
    if (!status)
    {
        // Completion failure does not prove that the media stayed unchanged.
        for (auto& entry : entries_)
        {
            if (entry.block == block)
            {
                entry.valid = false;
            }
        }
        ++stats_.errors;
        return status;
    }
    ++stats_.device_writes;
    stats_.bytes_written += in.size();
    for (auto& entry : entries_)
    {
        if (entry.valid && entry.block == block)
        {
            bulk::copy(entry.data.data(), in.data(), in.size());
            return Status::success();
        }
    }
    return Status::success();
}

Status PartitionTable::parse_mbr(std::span<const std::byte> sector)
{
    if (sector.size() < driver::block_sector_size)
    {
        return Status::invalid_argument("MBR sector is too small");
    }
    if (std::to_integer<u8>(sector[510]) != 0x55 || std::to_integer<u8>(sector[511]) != 0xaa)
    {
        return Status::invalid_argument("MBR signature is invalid");
    }
    partitions_ = {};
    for (usize i = 0; i < 4; ++i)
    {
        const usize offset = 446 + i * 16;
        const u8 type = std::to_integer<u8>(sector[offset + 4]);
        const u32 first_lba = read_le32(sector, offset + 8);
        const u32 count = read_le32(sector, offset + 12);
        if (type == 0 || count == 0)
        {
            continue;
        }
        if (auto status = partitions_.push_back(Partition{.type = type, .first_lba = first_lba, .block_count = count});
            !status.ok())
        {
            return status;
        }
    }
    return partitions_.empty() ? Status::not_found("MBR has no partitions") : Status::success();
}

const Partition* PartitionTable::partition(usize index) const
{
    return index < partitions_.size() ? &partitions_[index] : nullptr;
}

} // namespace ok::fs
