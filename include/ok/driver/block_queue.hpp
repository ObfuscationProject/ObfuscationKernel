#pragma once

#include "ok/core/types.hpp"

#include <span>

namespace ok::driver
{
// The queue copies the descriptor. The caller owns the bytes until terminal poll.
struct BlockTransfer
{
    enum class Kind : u8
    {
        read,
        write,
        flush
    };
    Kind kind{};
    u64 first_block{};
    std::span<std::byte> out{};
    std::span<const std::byte> in{};
    bool fua{};

    bool barrier() const
    {
        return fua || kind == Kind::flush;
    }
};

struct BlockLimits
{
    usize depth{}, bytes{};
    bool fua{};
};

// Limits are fixed through device retirement. Tags identify individual
// completions even when the transport consumes another tag's used entry.
// A refusal borrows nothing. False is pending. True or an error fences DMA.
// Poll must make progress on any CPU without another scheduler turn.
class BlockQueue
{
public:
    virtual ~BlockQueue() = default;
    [[nodiscard]] virtual BlockLimits limits() const = 0;
    virtual Result<u64> submit(BlockTransfer request) = 0;
    virtual Result<bool> poll_tag(u64 tag) = 0;
};
} // namespace ok::driver
