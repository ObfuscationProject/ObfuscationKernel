#pragma once

#include "ok/arch/arch.hpp"
#include "ok/block/contention.hpp"
#include "ok/core/types.hpp"
#include "ok/driver/block_queue.hpp"
#include "ok/smp/lock.hpp"

#include <array>
#include <optional>
#include <span>
#include <utility>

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

namespace ok::block
{
// One owner serializes progress. Results stay in issue order. A failure
// stops admission but never returns borrowed storage before the last poll.
class Batch final : private NonCopyable
{
public:
    static constexpr usize capacity = driver::BlockSubmission::batch_limit;

    Status add(driver::BlockTransfer request)
    {
        if (issued_ || count_ == capacity || (count_ && (request.barrier() || slots_[0].request.barrier())))
        {
            return Status::busy("block batch full or fenced");
        }
        slots_[count_++] = {.request = request};
        return {};
    }

    // A waiter that polls another volume's batch is `helping`. It neither
    // makes way nor polls further volumes.
    bool poll(driver::BlockQueue& queue, bool helping = false)
    {
        starved_ = false;
        if (!issued_ && !helping && !std::exchange(polite_, true))
        {
            make_way();
        }
        const auto depth = queue.limits().depth;
        if (!depth)
        {
            status_ = Status::unsupported("block queue has no slots");
        }
        while (status_ && issued_ < count_ && pending_ < depth)
        {
            auto& slot = slots_[issued_];
            auto tag = queue.submit(slot.request);
            if (!tag)
            {
                if (refused(tag.status()))
                {
                    // With nothing in flight here, another volume has the slots.
                    starved_ = !pending_;
                    break;
                }
                slot.status = status_ = tag.status();
                ++issued_;
                break;
            }
            slot.tag = tag.value();
            slot.pending = true;
            ++pending_;
            ++issued_;
        }
        for (usize i = 0; i < issued_; ++i)
        {
            auto& slot = slots_[i];
            if (!slot.pending)
            {
                continue;
            }
            const auto result = queue.poll_tag(slot.tag);
            if (result && !result.value())
            {
                continue;
            }
            slot.pending = false;
            --pending_;
            slot.status = result.status();
            if (status_ && !result)
            {
                status_ = slot.status;
            }
        }
        if (starved_ && !helping)
        {
            poll_holders();
        }
        return !pending_ && (!status_ || issued_ == count_);
    }

    Status drain(driver::BlockQueue& queue)
    {
        const smp::SpinningScope spinning;
        std::optional<SlotWaiter> waiter;
        while (!poll(queue))
        {
            if (!starved_)
            {
                waiter.reset();
            }
            else if (!waiter)
            {
                waiter.emplace();
            }
            smp::serve_while_spinning();
            arch::ArchOperations::spin_pause();
        }
        return status_;
    }

    // The last poll was refused with no request of this batch in flight.
    [[nodiscard]] bool starved() const
    {
        return starved_;
    }

    Status status() const
    {
        return status_;
    }

    Status result(usize index) const
    {
        if (index >= issued_)
        {
            return Status::interrupted("block request was not issued");
        }
        return slots_[index].pending ? Status::would_block() : slots_[index].status;
    }

    void reset()
    {
        if (!pending_)
        {
            issued_ = count_ = 0;
            status_ = {};
            starved_ = polite_ = false;
        }
    }

private:
    struct Slot
    {
        driver::BlockTransfer request{};
        Status status{};
        u64 tag{};
        bool pending{};
    };

    std::array<Slot, capacity> slots_{};
    usize count_{}, issued_{}, pending_{};
    Status status_{};
    bool starved_{}, polite_{};
};
} // namespace ok::block
