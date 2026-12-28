#pragma once

#include "../path_metrics.hpp"
#include "checksum.hpp"
#include "ok/fs/page_cache.hpp"

#include <new>

namespace ok::fs::ext4_detail
{
// The permanent root is a directory. Its otherwise unused FilePageCache
// owns slot zero (tags) and the clean block images, under fs_provider.
class MetadataCache
{
public:
    enum class Kind : u32
    {
        table,
        directory,
        extent,
        inode_bitmap,
        block_bitmap
    };

    struct Key
    {
        u32 block;
        Kind kind;
        u32 owner{}, generation{}, format{};
        bool operator==(const Key&) const = default;
    };

    MetadataCache(const FilePageCache& pages, memory::MemoryManager* memory, const memory::ChargeAccount& account)
        : pages_(const_cast<FilePageCache&>(pages))
    {
        if (!memory)
        {
            return;
        }
        auto& frames = memory->frames();
        if (reclaim(pages_, memory))
        {
            return;
        }
        usize budget = frames.total_frames() / 1024;
        if (budget > account.limit() / 8)
        {
            budget = account.limit() / 8;
        }
        if (budget >= 2)
        {
            capacity_ = budget > slots ? slots : budget - 1;
        }
    }

    static bool reclaim(FilePageCache& pages, memory::MemoryManager* memory)
    {
        if (memory
            && memory->frames().free_frames()
                   <= memory->objects().reserve_frames() + memory->frames().total_frames() / 32)
        {
            static_cast<void>(pages.clear());
            return true;
        }
        return false;
    }

    static void forget(FilePageCache& pages, u32 block)
    {
        if (auto* index = tags(pages))
        {
            for (auto& tag : index->entries)
            {
                if (tag.key.block == block)
                {
                    tag = {};
                }
            }
        }
    }

    template <class Load, class Verify>
    Status read(
        Key key,
        u32 mask,
        std::span<std::byte> bytes,
        bool bypass,
        Load load,
        Verify verify,
        usize offset = 0,
        std::span<std::byte> record = {}
    )
    {
        OK_PATH_COUNT(metadata);
        if (offset > bytes.size() || record.size() > bytes.size() - offset)
        {
            return Status::invalid_argument("ext4 record outside metadata block");
        }
        const auto checked = [&]() -> Status
        {
            auto status = verify();
            if (status && !record.empty())
            {
                __builtin_memcpy(record.data(), bytes.data() + offset, record.size());
            }
            return status;
        };
        if (bypass || !capacity_)
        {
            auto status = load();
            return status ? checked() : status;
        }
        if (auto* index = tags(pages_))
        {
            for (usize i = 0; i < capacity_; ++i)
            {
                auto& tag = index->entries[i];
                if (!tag.checked || tag.key != key)
                {
                    continue;
                }
                auto page = pages_.lookup(i + 1);
                if (!page)
                {
                    tag = {};
                    break;
                }
                OK_PATH_COUNT(hits);
                const auto* data = reinterpret_cast<const std::byte*>(page.value().address);
                // A verified inode needs only its own record. A new mask still
                // follows the full block verification path.
                const bool verified = tag.checked & mask;
                auto output = verified && !record.empty() ? record : bytes;
#ifdef OK_HOST_PATH_METRICS
                path_metrics.cache_bytes += output.size();
#endif
                __builtin_memcpy(output.data(), data + (verified && !record.empty() ? offset : 0), output.size());
                if (!verified)
                {
                    if (auto status = checked(); !status)
                    {
                        static_cast<void>(pages_.clear());
                        return status;
                    }
                    tag.checked |= mask;
                }
                return {};
            }
        }
        if (auto status = load(); !status)
        {
            return status;
        }
        if (auto status = checked(); !status)
        {
            forget(pages_, key.block);
            return status;
        }
        insert(key, mask, bytes);
        return {};
    }

private:
    static constexpr usize slots = 63;

    struct Tag
    {
        Key key{};
        u32 checked{};
    };

    struct Index
    {
        std::array<Tag, slots> entries{};
        usize next{};
    };

    static_assert(sizeof(Index) <= 4096);

    static Index* tags(FilePageCache& pages)
    {
        auto frame = pages.lookup(0);
        return frame ? reinterpret_cast<Index*>(frame.value().address) : nullptr;
    }

    void insert(Key key, u32 mask, std::span<const std::byte> bytes)
    {
        auto* index = tags(pages_);
        if (!index)
        {
            auto frame = pages_.obtain(0);
            if (!frame)
            {
                return;
            }
            index = ::new (reinterpret_cast<void*>(frame.value().address)) Index{};
        }
        usize slot = index->next;
        for (usize i = 0; i < capacity_; ++i)
        {
            if (!index->entries[i].checked)
            {
                slot = i;
                break;
            }
        }
        auto page = pages_.obtain(slot + 1);
        if (!page)
        {
            static_cast<void>(pages_.clear());
            return;
        }
        if (index->entries[slot].checked)
        {
            OK_PATH_COUNT(evictions);
        }
        __builtin_memcpy(reinterpret_cast<void*>(page.value().address), bytes.data(), bytes.size());
        index->entries[slot] = {key, mask};
        index->next = (slot + 1) % capacity_;
    }

    FilePageCache& pages_;
    usize capacity_{};
};

struct BitmapChecksum
{
    u32 expected{}, mask{};

    BitmapChecksum(const std::byte* descriptor, bool inode, u32 width, bool enabled)
    {
        if (enabled)
        {
            expected = le16(descriptor + (inode ? 0x1a : 0x18));
            mask = 0xffff;
            if (width >= 64)
            {
                expected |= u32(le16(descriptor + (inode ? 0x3a : 0x38))) << 16;
                mask = ~u32{0};
            }
        }
    }

    Status verify(u32 seed, const std::byte* bytes, usize size) const
    {
        if (mask && (bitmap_checksum(seed, bytes, size) & mask) != expected)
        {
            return Status::io_error("ext4 bitmap checksum mismatch");
        }
        return {};
    }
};
} // namespace ok::fs::ext4_detail
