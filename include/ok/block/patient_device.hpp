#pragma once

#include "ok/block/contention.hpp"
#include "ok/driver/driver.hpp"

#include <span>

namespace ok::block
{
// The synchronous calls of a mounted volume. Unlike a raw device it never
// answers busy, which a filesystem could only take for an I/O error.
class PatientDevice final
{
public:
    constexpr PatientDevice(driver::BlockDevice* device = nullptr) noexcept
        : device_(device)
    {
    }

    [[nodiscard]] explicit operator bool() const noexcept
    {
        return device_;
    }

    const PatientDevice* operator->() const noexcept
    {
        return this;
    }

    [[nodiscard]] driver::BlockGeometry geometry() const
    {
        return device_->geometry();
    }

    [[nodiscard]] driver::BlockQueue* block_queue() const
    {
        return device_->block_queue();
    }

    Status read_blocks(u64 first, std::span<std::byte> out) const
    {
        return wait_out([&] { return device_->read_blocks(first, out); });
    }

    Status write_blocks(u64 first, std::span<const std::byte> in) const
    {
        return wait_out([&] { return device_->write_blocks(first, in); });
    }

    Status flush() const
    {
        return wait_out([&] { return device_->flush(); });
    }

private:
    driver::BlockDevice* device_;
};
} // namespace ok::block
