#pragma once
#include "ok/abi/linux_open.hpp"
#include "ok/abi/linux_timer.hpp"

namespace ok::abi::linux_user
{
struct QueueAttributes
{
    i64 flags{}, maximum{}, size{}, count{};
    bool operator==(const QueueAttributes&) const = default;
};

constexpr usize queue_arguments(Operation op)
{
    switch (op)
    {
        case Operation::mq_open:
            return 4;
        case Operation::mq_unlink:
            return 1;
        case Operation::mq_notify:
            return 2;
        case Operation::mq_getsetattr:
            return 3;
        case Operation::mq_timedsend:
        case Operation::mq_timedreceive:
        case Operation::mq_timedsend_time64:
        case Operation::mq_timedreceive_time64:
            return 5;
        default:
            return 0;
    }
}

template <Profile P>
struct QueueCodec : TimerCodec<P>
{
    using Flags = OpenCodec<P>;
    static constexpr usize width = Codec<P>::profile.word_bytes;
    using Record = std::array<u8, 8 * width>;

    static constexpr TimeFormat format(Operation op)
    {
        return op == Operation::mq_timedsend_time64 || op == Operation::mq_timedreceive_time64
                   ? TimeFormat::kernel_timespec
                   : TimeFormat::legacy_timespec;
    }

    static constexpr usize offset(usize byte, usize size)
    {
        return Codec<P>::profile.big_endian ? size - 1 - byte : byte;
    }

    static constexpr QueueAttributes decode(const Record& record)
    {
        auto field = [&](usize index) -> i64
        {
            u64 value{};
            for (usize i = 0; i < width; ++i)
            {
                value |= u64{record[index * width + offset(i, width)]} << (8 * i);
            }
            return width == 4 ? static_cast<i32>(value) : static_cast<i64>(value);
        };
        return {field(0), field(1), field(2), field(3)};
    }

    static constexpr Record encode(QueueAttributes attributes)
    {
        Record record{};
        usize index{};
        for (auto value : {attributes.flags, attributes.maximum, attributes.size, attributes.count})
        {
            for (usize i = 0; i < width; ++i)
            {
                record[index * width + offset(i, width)] = static_cast<u8>(static_cast<u64>(value) >> (8 * i));
            }
            ++index;
        }
        return record;
    }

    static constexpr std::array<u8, 4> priority(u32 value)
    {
        std::array<u8, 4> record{};
        for (usize i = 0; i < 4; ++i)
        {
            record[offset(i, 4)] = static_cast<u8>(value >> (8 * i));
        }
        return record;
    }
};
} // namespace ok::abi::linux_user
