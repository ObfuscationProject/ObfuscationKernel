#pragma once

#include <ok/net/tcp_wire.hpp>

namespace ok::net::tcp
{
// Sorted half-open offsets from SND.UNA. Only a cumulative ACK frees bytes.
class Scoreboard final
{
public:
    struct Block
    {
        u32 start{}, end{};
    };

    struct Flight
    {
        u32 pipe{};
        Block hole{}, tail{};
        bool lost{};
    };

    void clear()
    {
        count_ = 0;
        end_recovery();
    }

    bool empty() const
    {
        return !count_;
    }

    void advance(u32 bytes)
    {
        high_ = high_ > bytes ? high_ - bytes : 0;
        first_ = first_ > bytes ? first_ - bytes : 0;
        rescue_.start = rescue_.start > bytes ? rescue_.start - bytes : 0;
        rescue_.end = rescue_.end > bytes ? rescue_.end - bytes : 0;
        usize kept{};
        for (usize i = 0; i < count_; ++i)
        {
            const auto block = blocks_[i];
            // An ACK stopping inside a reported range may mean reneging.
            if (block.start > bytes)
            {
                blocks_[kept++] = {block.start - bytes, block.end - bytes};
            }
        }
        count_ = kept;
    }

    bool update(const wire::Tcp& segment, u32 una, u32 sent)
    {
        bool changed{};
        wire::TcpOptions cursor{segment.options, segment.fields.flags};
        for (;;)
        {
            auto option = cursor.next();
            if (!option || !option.value())
            {
                return changed;
            }
            const auto& o = *option.value();
            if (o.kind != 5 || o.data.size() % 8)
            {
                continue;
            }
            for (usize i = 0; i < o.data.size(); i += 8)
            {
                const u32 start = wire::tcp_detail::be32(o.data, i) - una;
                const u32 end = wire::tcp_detail::be32(o.data, i + 4) - una;
                if (start && start < end && end <= sent)
                {
                    changed |= insert(start, end);
                }
            }
        }
    }

    u32 head(u32 size) const
    {
        return count_ && blocks_[0].start < size ? blocks_[0].start : size;
    }

    // RFC 6675 IsLost and SetPipe, once per hole rather than per byte.
    Flight flight(u32 sent, u32 mss) const
    {
        Flight result{};
        u32 end = sent, above{};
        for (usize i = count_ + 1; i; --i)
        {
            const auto start = i == 1 ? 0 : blocks_[i - 2].end;
            const bool lost = count_ + 1 - i >= 3 || above > 2 * mss;
            if (!lost)
            {
                result.pipe += end - start;
            }
            if (high_ > start)
            {
                result.pipe += (high_ < end ? high_ : end) - start;
            }
            if (end > high_ && end > start)
            {
                Block gap{start > high_ ? start : high_, end};
                // A later SACK can turn a rescued tail into an interior hole.
                if (gap.start < rescue_.end && gap.end > rescue_.start)
                {
                    const auto left = gap.start > rescue_.start ? gap.start : rescue_.start;
                    const auto right = gap.end < rescue_.end ? gap.end : rescue_.end;
                    result.pipe += right - left;
                    if (gap.start < left)
                    {
                        gap.end = left;
                    }
                    else
                    {
                        gap.start = right;
                    }
                }
                if (!result.tail.end && gap.start < gap.end)
                {
                    result.tail = gap;
                }
                if (above && gap.start < gap.end)
                {
                    result.hole = gap;
                    result.lost = lost;
                }
            }
            if (i > 1)
            {
                end = blocks_[i - 2].start;
                above += start - end;
            }
        }
        return result;
    }

    void retransmitted(u32 start, u32 end, bool rescue)
    {
        if (rescue)
        {
            rescue_ = {start, end};
            rescued_ = true;
        }
        else
        {
            if (!started_)
            {
                started_ = true;
                first_ = end;
            }
            if (end > high_)
            {
                high_ = end;
            }
        }
    }

    bool can_rescue() const
    {
        return started_ && !first_ && !rescued_;
    }

    void end_recovery()
    {
        high_ = first_ = 0;
        rescue_ = {};
        started_ = rescued_ = false;
    }

private:
    bool insert(u32 start, u32 end)
    {
        usize first{};
        while (first < count_ && blocks_[first].end < start)
        {
            ++first;
        }
        usize last = first;
        while (last < count_ && blocks_[last].start <= end)
        {
            const auto block = blocks_[last++];
            if (block.start <= start && block.end >= end)
            {
                return false;
            }
            start = block.start < start ? block.start : start;
            end = block.end > end ? block.end : end;
        }
        if (first == last)
        {
            if (count_ == blocks_.size())
            {
                return false;
            }
            for (usize i = count_++; i > first; --i)
            {
                blocks_[i] = blocks_[i - 1];
            }
        }
        else
        {
            for (usize i = last; i < count_; ++i)
            {
                blocks_[first + 1 + i - last] = blocks_[i];
            }
            count_ -= last - first - 1;
        }
        blocks_[first] = {start, end};
        return true;
    }

    std::array<Block, 32> blocks_{};
    usize count_{};
    u32 high_{}, first_{};
    Block rescue_{};
    bool started_{}, rescued_{};
};
} // namespace ok::net::tcp
