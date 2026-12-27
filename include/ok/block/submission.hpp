#pragma once

#include "ok/core/types.hpp"

#include <span>

namespace ok::driver
{
class BlockDevice;

struct BlockWrite
{
    u64 first_block{};
    std::span<const std::byte> bytes{};
};

// Optional companion to one BlockDevice. A successful submit owns the
// request and borrows its batch and bytes until poll returns true or an error.
// Preserve the order and durability semantics of the synchronous device.
// A refused submit leaves no request or DMA ownership behind.
// Exactly one request may be outstanding. Poll must make progress without
// another kernel turn, including on timeout, and may run on another CPU.
class BlockSubmission
{
public:
    virtual ~BlockSubmission() = default;
    virtual BlockDevice& device() = 0;
    static constexpr usize batch_limit = 8;
    virtual Status submit_writes(std::span<const BlockWrite> batch) = 0;
    virtual Status submit_flush() = 0;
    virtual Result<bool> poll() = 0;
};
} // namespace ok::driver
