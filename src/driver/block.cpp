#include "../core/storage_accounting.hpp"
#include "ok/arch/bytes.hpp"
#include "ok/driver/driver.hpp"

#include <new>

namespace ok::driver
{

Status NullBlockDriver::probe()
{
    return Status::success();
}

Status NullBlockDriver::start()
{
    started_ = true;
    stats_ = {};
    return Status::success();
}

Status NullBlockDriver::stop()
{
    started_ = false;
    return Status::success();
}

BlockGeometry NullBlockDriver::geometry() const
{
    return BlockGeometry{.block_count = 0, .block_size = block_sector_size, .writable = true};
}

Status NullBlockDriver::read_blocks(u64, std::span<std::byte> out)
{
    if (!started_)
    {
        ++stats_.errors;
        return Status::not_initialized("null block driver not started");
    }
    ++stats_.read_operations;
    stats_.bytes_read += out.size();
    for (auto& byte : out)
    {
        byte = std::byte{0};
    }
    return Status::success();
}

Status NullBlockDriver::write_blocks(u64, std::span<const std::byte> in)
{
    if (!started_)
    {
        ++stats_.errors;
        return Status::not_initialized("null block driver not started");
    }
    ++stats_.write_operations;
    stats_.bytes_written += in.size();
    return Status::success();
}

Status NullBlockDriver::read(uptr offset, std::span<std::byte> out)
{
    return read_blocks(offset / block_sector_size, out);
}

Status NullBlockDriver::write(uptr offset, std::span<const std::byte> in)
{
    return write_blocks(offset / block_sector_size, in);
}

template <usize Bytes>
DiagnosticDisk<Bytes>::~DiagnosticDisk()
{
    static_cast<void>(clear());
}

template <usize Bytes>
Status DiagnosticDisk<Bytes>::clear()
{
    first_.fill(std::byte{});
    for (usize i = 1; i < pages; ++i)
    {
        if (data_[i])
        {
            if (auto status = this->release_buffer(data_[i]); !status)
            {
                return status;
            }
            data_[i] = nullptr;
        }
    }
    return {};
}

template <usize Bytes>
void DiagnosticDisk<Bytes>::read(usize offset, std::span<std::byte> out) const
{
    while (!out.empty())
    {
        const auto start = offset % page_size;
        const auto count = out.size() < page_size - start ? out.size() : page_size - start;
        if (const auto* page = data_[offset / page_size])
        {
            bulk::copy(out.data(), page + start, count);
        }
        else
        {
            bulk::fill(out.data(), 0, count);
        }
        offset += count;
        out = out.subspan(count);
    }
}

template <usize Bytes>
Status DiagnosticDisk<Bytes>::prepare(usize offset, usize bytes)
{
    if (!bytes)
    {
        return {};
    }
    // Admit the entire transfer before changing even a previously backed sector.
    const auto end = (offset + bytes + page_size - 1) / page_size;
    if (offset / page_size + 1 == end && data_[end - 1])
    {
        return {};
    }
    std::array<u32, (pages + 31) / 32> added{};
    for (usize i = offset / page_size; i < end; ++i)
    {
        if (data_[i])
        {
            continue;
        }
        auto page = this->allocate_buffer();
        if (!page)
        {
            for (usize j = offset / page_size; j < i; ++j)
            {
                if (added[j / 32] & (u32{1} << (j % 32)))
                {
                    if (auto status = this->release_buffer(data_[j]); !status)
                    {
                        return status;
                    }
                    data_[j] = nullptr;
                }
            }
            return page.status();
        }
        data_[i] = ::new (page.value()) std::byte[page_size];
        added[i / 32] |= u32{1} << (i % 32);
    }
    return {};
}

template <usize Bytes>
Status DiagnosticDisk<Bytes>::write(usize offset, std::span<const std::byte> in)
{
    if (auto status = prepare(offset, in.size()); !status)
    {
        return status;
    }
    while (!in.empty())
    {
        const auto start = offset % page_size;
        const auto count = in.size() < page_size - start ? in.size() : page_size - start;
        bulk::copy(data_[offset / page_size] + start, in.data(), count);
        offset += count;
        in = in.subspan(count);
    }
    return {};
}

template class DiagnosticDisk<ram_block_storage_size>;
template class DiagnosticDisk<virtio_block_storage_size>;

Status RamBlockDriver::probe()
{
    return Status::success();
}

Status RamBlockDriver::start()
{
    started_ = true;
    stats_ = {};
    return Status::success();
}

Status RamBlockDriver::stop()
{
    started_ = false;
    return Status::success();
}

BlockGeometry RamBlockDriver::geometry() const
{
    return BlockGeometry{
        .block_count = ram_block_sector_count,
        .block_size = block_sector_size,
        .writable = true,
    };
}

Status RamBlockDriver::check_transfer(u64 first_block, usize byte_count) const
{
    if (!started_)
    {
        return Status::not_initialized("RAM block driver not started");
    }
    if ((byte_count % block_sector_size) != 0)
    {
        return Status::invalid_argument("block transfer size is not sector aligned");
    }
    const auto block_count = static_cast<u64>(byte_count / block_sector_size);
    if (first_block > ram_block_sector_count || block_count > ram_block_sector_count - first_block)
    {
        return Status::invalid_argument("block transfer is out of range");
    }
    return Status::success();
}

Status RamBlockDriver::read_blocks(u64 first_block, std::span<std::byte> out)
{
    if (auto status = check_transfer(first_block, out.size()); !status.ok())
    {
        ++stats_.errors;
        return status;
    }
    ++stats_.read_operations;
    stats_.bytes_read += out.size();
    sched::block_traffic[smp::current_cpu()].reads += out.size();
    const auto offset = static_cast<usize>(first_block) * block_sector_size;
    storage_.read(offset, out);
    return Status::success();
}

Status RamBlockDriver::prepare_write(u64 first_block, usize bytes)
{
    if (auto status = check_transfer(first_block, bytes); !status)
    {
        return status;
    }
    return storage_.prepare(static_cast<usize>(first_block) * block_sector_size, bytes);
}

Status RamBlockDriver::write_blocks(u64 first_block, std::span<const std::byte> in)
{
    if (auto status = check_transfer(first_block, in.size()); !status.ok())
    {
        ++stats_.errors;
        return status;
    }
    if (auto status = storage_.write(static_cast<usize>(first_block) * block_sector_size, in); !status)
    {
        ++stats_.errors;
        return status;
    }
    ++stats_.write_operations;
    stats_.bytes_written += in.size();
    sched::block_traffic[smp::current_cpu()].writes += in.size();
    return Status::success();
}

Status RamBlockDriver::clear()
{
    if (!started_)
    {
        return Status::not_initialized("RAM block driver not started");
    }
    return storage_.clear();
}

Status VirtioBlockDriver::probe()
{
    return Status::success();
}

Status VirtioBlockDriver::start()
{
    started_ = true;
    stats_ = {};
    return Status::success();
}

Status VirtioBlockDriver::stop()
{
    started_ = false;
    bound_ = false;
    return Status::success();
}

Status VirtioBlockDriver::bind(const PciDevice& device)
{
    if (!started_)
    {
        return Status::not_initialized("virtio block driver not started");
    }
    if (device.id.vendor_id != 0x1af4 || device.id.class_code != 0x01)
    {
        return Status::invalid_argument("PCI device is not a virtio block device");
    }
    device_ = device;
    bound_ = true;
    return Status::success();
}

BlockGeometry VirtioBlockDriver::geometry() const
{
    return BlockGeometry{
        .block_count = virtio_block_sector_count,
        .block_size = block_sector_size,
        .writable = true,
    };
}

Status VirtioBlockDriver::check_transfer(u64 first_block, usize byte_count) const
{
    if (!started_)
    {
        return Status::not_initialized("virtio block driver not started");
    }
    if (!bound_)
    {
        return Status::not_initialized("virtio block driver has no PCI device");
    }
    if ((byte_count % block_sector_size) != 0)
    {
        return Status::invalid_argument("block transfer size is not sector aligned");
    }
    const auto block_count = static_cast<u64>(byte_count / block_sector_size);
    if (first_block > virtio_block_sector_count || block_count > virtio_block_sector_count - first_block)
    {
        return Status::invalid_argument("block transfer is out of range");
    }
    return Status::success();
}

Status VirtioBlockDriver::read_blocks(u64 first_block, std::span<std::byte> out)
{
    if (auto status = check_transfer(first_block, out.size()); !status.ok())
    {
        ++stats_.errors;
        return status;
    }
    ++stats_.read_operations;
    stats_.bytes_read += out.size();
    sched::block_traffic[smp::current_cpu()].reads += out.size();
    const auto offset = static_cast<usize>(first_block) * block_sector_size;
    storage_.read(offset, out);
    return Status::success();
}

Status VirtioBlockDriver::prepare_write(u64 first_block, usize bytes)
{
    if (auto status = check_transfer(first_block, bytes); !status)
    {
        return status;
    }
    return storage_.prepare(static_cast<usize>(first_block) * block_sector_size, bytes);
}

Status VirtioBlockDriver::write_blocks(u64 first_block, std::span<const std::byte> in)
{
    if (auto status = check_transfer(first_block, in.size()); !status.ok())
    {
        ++stats_.errors;
        return status;
    }
    if (auto status = storage_.write(static_cast<usize>(first_block) * block_sector_size, in); !status)
    {
        ++stats_.errors;
        return status;
    }
    ++stats_.write_operations;
    stats_.bytes_written += in.size();
    sched::block_traffic[smp::current_cpu()].writes += in.size();
    return Status::success();
}

Status VirtioBlockDriver::clear()
{
    if (!started_)
    {
        return Status::not_initialized("virtio block driver not started");
    }
    return storage_.clear();
}

} // namespace ok::driver
