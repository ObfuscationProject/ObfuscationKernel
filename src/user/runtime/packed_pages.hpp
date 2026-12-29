#pragma once

#include "ok/user/native_page_pool.hpp"
#include "page_block.hpp"

namespace ok::user::native
{
// IDs survive compaction. A bin never reuses a serial, even after returning its frame.
class PackedPages
{
    using Frame = memory::PhysicalFrame;
    using Lock = smp::FineLock<smp::LockRank::page_cache>;

    struct Header
    {
        u32 id{}, references{}, size{}, checksum{};
    };

    struct Bin
    {
        Frame frame{};
        usize used{};
        u32 serial{};

        u8* data() const
        {
            return reinterpret_cast<u8*>(frame.address);
        }

        bool fits(usize bytes) const
        {
            return serial < 0xffffff && bytes <= PageBlock::bytes - used;
        }
    };

public:
    // The caller owns an isolated frame. On refusal it remains byte-for-byte intact.
    Result<u32> put(NativePagePool& pool, Frame frame)
    {
        const Lock::Guard guard(lock_);
        auto& stats = pool.backing()->counters;
        const std::span<const u8, PageBlock::bytes> input{reinterpret_cast<const u8*>(frame.address), PageBlock::bytes};
        u8 any{};
        for (u8 byte : input)
        {
            any |= byte;
        }
        if (!any)
        {
            if (auto status = pool.finish_isolated(frame, true); !status)
            {
                return status;
            }
            ++stats.zero;
            return u32{0};
        }
        const usize length = codec_.encode(input, scratch_);
        if (!length)
        {
            return Status::no_memory("page does not shrink");
        }
        const usize size = length + sizeof(Header);
        Bin* target = nullptr;
        for (auto& bin : bins_)
        {
            if (bin.fits(size) && (!target || bin.used > target->used))
            {
                target = &bin;
            }
        }
        if (!target)
        {
            return Status::no_memory("no compressed page slot");
        }
        const u32 id = ((target->serial + 1) << 8) | static_cast<u32>(target - bins_.data());
        Header header{id, 1, static_cast<u32>(length), PageBlock::checksum(input)};
        if (target->used)
        {
            if (auto status = pool.finish_isolated(frame, true); !status)
            {
                return status;
            }
        }
        else
        {
            target->frame = frame;
            ++stats.bins;
        }
        ++target->serial;
        auto* dest = target->data() + target->used;
        __builtin_memcpy(dest, &header, sizeof(header));
        __builtin_memcpy(dest + sizeof(header), scratch_.data(), length);
        target->used += size;
        ++stats.packed;
        return id;
    }

    Status read(u32 id, Frame destination)
    {
        std::span<u8, PageBlock::bytes> output{reinterpret_cast<u8*>(destination.address), PageBlock::bytes};
        if (!id)
        {
            NativePagePool::clear_pages(destination.address, 1);
            return {};
        }
        return visit(
            id,
            [&](Bin& bin, usize at, Header h)
            {
                return PageBlock::decode({bin.data() + at + sizeof(h), h.size}, output)
                               && PageBlock::checksum(output) == h.checksum
                           ? Status{}
                           : Status::fault("compressed page checksum or encoding mismatch");
            }
        );
    }

    // At zero headroom the last owner can expand directly into its own bin.
    Result<Frame> take_last(NativePagePool& pool, u32 id)
    {
        const Lock::Guard guard(lock_);
        auto& bin = bins_[id & 255];
        Header h{};
        if (!id || bin.used <= sizeof(h))
        {
            return Status::no_memory("no exclusive compressed backing");
        }
        __builtin_memcpy(&h, bin.data(), sizeof(h));
        if (h.id != id || h.references != 1 || h.size != bin.used - sizeof(h) || h.size > scratch_.size())
        {
            return Status::no_memory("shared compressed backing");
        }
        __builtin_memcpy(scratch_.data(), bin.data() + sizeof(h), h.size);
        std::span<u8, PageBlock::bytes> output{bin.data(), PageBlock::bytes};
        auto status = PageBlock::decode({scratch_.data(), h.size}, output) && PageBlock::checksum(output) == h.checksum
                          ? pool.finish_isolated(bin.frame, false)
                          : Status::fault("bad compressed page");
        if (!status)
        {
            __builtin_memcpy(bin.data(), &h, sizeof(h));
            __builtin_memcpy(bin.data() + sizeof(h), scratch_.data(), h.size);
            return status;
        }
        const auto frame = bin.frame;
        bin.frame = {};
        bin.used = 0;
        --pool.backing()->counters.bins;
        --pool.backing()->counters.packed;
        return frame;
    }

    Status retain(NativePagePool& pool, u32 id)
    {
        if (!id)
        {
            ++pool.backing()->counters.zero;
            return {};
        }
        return visit(
            id,
            [](Bin& bin, usize at, Header h)
            {
                if (h.references == ~u32{0})
                {
                    return Status::overflow("compressed reference overflow");
                }
                ++h.references;
                __builtin_memcpy(bin.data() + at, &h, sizeof(h));
                return Status{};
            }
        );
    }

    Status drop(NativePagePool& pool, u32 id)
    {
        auto& stats = pool.backing()->counters;
        if (!id)
        {
            --stats.zero;
            return {};
        }
        return visit(
            id,
            [&](Bin& bin, usize at, Header h)
            {
                if (--h.references)
                {
                    __builtin_memcpy(bin.data() + at, &h, sizeof(h));
                    return Status{};
                }
                const usize length = sizeof(h) + h.size;
                if (bin.used == length)
                {
                    if (auto status = pool.finish_isolated(bin.frame, true); !status)
                    {
                        return status;
                    }
                    bin.frame = {};
                    --stats.bins;
                }
                else
                {
                    bulk::move(bin.data() + at, bin.data() + at + length, bin.used - at - length);
                }
                bin.used -= length;
                --stats.packed;
                return Status{};
            }
        );
    }

private:
    Status visit(u32 id, auto visitor)
    {
        const Lock::Guard guard(lock_);
        auto& bin = bins_[id & 255];
        for (usize at = 0; at < bin.used;)
        {
            Header h;
            if (sizeof(h) > bin.used - at)
            {
                break;
            }
            __builtin_memcpy(&h, bin.data() + at, sizeof(h));
            if (!h.references || !h.size || h.size > bin.used - at - sizeof(h))
            {
                break;
            }
            if (h.id == id)
            {
                return visitor(bin, at, h);
            }
            at += sizeof(h) + h.size;
        }
        return Status::fault("compressed page lost its record");
    }

    Lock lock_{};
    std::array<Bin, 256> bins_{};
    PageBlock codec_{};
    std::array<u8, PageBlock::bytes - sizeof(Header) - 1> scratch_{};
};
} // namespace ok::user::native
