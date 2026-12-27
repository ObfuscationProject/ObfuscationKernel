#pragma once

#include "../smp/rcu_pool.hpp"
#include "ok/fs/vfs.hpp"

#if defined(OK_RAM_DIRECTORY_INDEX)
namespace ok::smp
{
[[nodiscard]] bool rcu_reader_available();
} // namespace ok::smp

namespace ok::fs
{
struct RamDirectoryIndex final : smp::RcuHead
{
    struct Entry
    {
        FixedString<max_path_segment> name{};
        RamNode* node{};
        u64 inode{};
    };

    u64 directory{};
    std::array<Entry, max_child_nodes> entries{};
    // One-based offsets. A half-full table always has a terminator.
    static constexpr usize buckets = 2 * max_child_nodes;
    std::array<u8, buckets> table{};

    [[nodiscard]] usize bucket(std::string_view name) const
    {
        u32 hash = 0;
        for (unsigned char c : name)
        {
            hash = hash * 33 + c;
        }
        usize slot = hash % buckets;
        while (table[slot] && entries[table[slot] - 1].name.view() != name)
        {
            slot = (slot + 1) % buckets;
        }
        return slot;
    }

    // The caller holds topology, the parent and the successful lookup's child.
    static void remember(RamNode& parent, RamNode& held);
    [[nodiscard]] Node* try_retain(RamNode& parent, std::string_view name) const;

    struct Retirement
    {
        RamDirectoryIndex* old{};

        void invalidate(RamNode& parent)
        {
            parent.index_hits_ = 0;
            old = parent.index_.load(std::memory_order_relaxed);
            if (old)
            {
                smp::rcu_publish(parent.index_, nullptr);
            }
        }

        ~Retirement();
    };
};

static_assert(sizeof(RamDirectoryIndex) <= 4096);
inline constinit smp::RcuPool<RamDirectoryIndex, 32, 128 * 1024> directory_indexes{};

inline RamDirectoryIndex::Retirement::~Retirement()
{
    if (old)
    {
        // The callback must not touch a possibly destroyed VFS.
        smp::call_rcu(*old, [](smp::RcuHead* head) { directory_indexes.reclaim(head); });
    }
}

inline void RamDirectoryIndex::remember(RamNode& parent, RamNode& held)
{
    // Avoid building for one-off walks and repeatedly modified directories.
    if (parent.index_.load(std::memory_order_relaxed) || ++parent.index_hits_ < 8)
    {
        return;
    }
    parent.index_hits_ = 0;
    auto reservation = directory_indexes.reserve();
    auto* index = reservation.get();
    if (!index)
    {
        return;
    }
    index->directory = parent.metadata_.attributes.inode;
    index->table.fill(0);
    u8 count = 0;
    for (auto* child = parent.first_child_; child; child = child->next)
    {
        auto* node = child->node;
        if (node != &held && !node->lock_.try_lock())
        {
            return;
        }
        const auto inode = node->metadata_.attributes.inode;
        const bool owned = node->owner_ == parent.owner_ && inode;
        if (node != &held)
        {
            node->lock_.unlock();
        }
        if (!owned)
        {
            return;
        }
        index->entries[count] = {child->name, node, inode};
        index->table[index->bucket(child->name.view())] = ++count;
    }
    reservation.publish(parent.index_);
}

inline Node* RamDirectoryIndex::try_retain(RamNode& parent, std::string_view name) const
{
    const auto position = table[bucket(name)];
    if (!position || !parent.lock_.try_lock())
    {
        return nullptr;
    }
    const auto& entry = entries[position - 1];
    auto* child = entry.node;
    Node* result = nullptr;
    // Validate before touching the slot. A stale index can outlive inode reuse,
    // but its address cannot be republished while this reader holds it.
    if (parent.index_.load(std::memory_order_acquire) == this && parent.metadata_.attributes.inode == directory
        && child->lock_.try_lock())
    {
        if (child->metadata_.attributes.inode == entry.inode && child->metadata_.type != NodeType::symlink
            && child->metadata_.link_count && child->retain_locked())
        {
            result = child;
        }
        child->lock_.unlock();
    }
    parent.lock_.unlock();
    return result;
}
} // namespace ok::fs
#else
namespace ok::fs
{
struct RamDirectoryIndex
{
    struct Retirement
    {
        void invalidate(RamNode&)
        {
        }
    };
};
} // namespace ok::fs
#endif
