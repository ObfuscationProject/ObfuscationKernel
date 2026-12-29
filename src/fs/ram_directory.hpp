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
        u16 offset{}, length{};
        RamNode* node{};
        u64 inode{};
    };

    u64 directory{};
    std::array<char, 2304> names{};
    std::array<Entry, indexed_child_nodes> entries{};
    // One-based offsets. A half-full table always has a terminator.
    static constexpr usize buckets = 2 * indexed_child_nodes;
    std::array<u8, buckets> table{};

    [[nodiscard]] usize bucket(std::string_view name) const
    {
        u32 hash = 0;
        for (unsigned char c : name)
        {
            hash = hash * 33 + c;
        }
        usize slot = hash % buckets;
        while (table[slot])
        {
            const auto& entry = entries[table[slot] - 1];
            if (std::string_view{names.data() + entry.offset, entry.length} == name)
            {
                break;
            }
            slot = (slot + 1) % buckets;
        }
        return slot;
    }

    // The caller holds topology, the parent and the successful lookup's child.
    static void remember(RamNode& parent, RamNode& held);
    [[nodiscard]] Node* try_retain(RamNode& parent, std::string_view name, NodeType* type = nullptr) const;
    [[nodiscard]] static Node* try_retain_for_change(RamNode& parent, std::string_view name, NodeType* type = nullptr);
    [[nodiscard]] Node* retain_locked(RamNode& parent, u8 position, NodeType* type) const;

    // Both publication states sit above the warm-up counts under the parent lock.
    static constexpr u8 indexed = 254;
    static constexpr u8 used = 255;
    static constexpr u8 max_threshold = 128;

    struct Retirement
    {
        RamDirectoryIndex* old{};

        void invalidate(RamNode& parent)
        {
            if (!parent.index_hits_)
            {
                return;
            }
            if (parent.index_hits_ >= indexed)
            {
                old = parent.index_.load(std::memory_order_relaxed);
                smp::rcu_publish(parent.index_, nullptr);
                if (parent.index_hits_ == used)
                {
                    parent.index_threshold_ = RamNode::initial_index_threshold;
                }
                else if (parent.index_threshold_ < max_threshold)
                {
                    parent.index_threshold_ *= 2;
                }
            }
            parent.index_hits_ = 0;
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
    if (parent.child_count_ > indexed_child_nodes || parent.index_hits_ >= indexed
        || ++parent.index_hits_ < parent.index_threshold_)
    {
        return;
    }
    parent.index_hits_ = 0;
    auto reservation = directory_indexes.reserve_optional();
    auto* index = reservation.get();
    if (!index)
    {
        return;
    }
    index->directory = parent.metadata_.attributes.inode;
    index->table.fill(0);
    u8 count = 0;
    u16 used_bytes{};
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
        const auto name = child->name.view();
        // Never publish a partial index or borrow mutable entry bytes.
        if (name.size() > index->names.size() - used_bytes)
        {
            return;
        }
        index->entries[count] = {used_bytes, static_cast<u16>(name.size()), node, inode};
        for (char c : name)
        {
            index->names[used_bytes++] = c;
        }
        index->table[index->bucket(name)] = ++count;
    }
    reservation.publish(parent.index_);
    parent.index_hits_ = indexed;
}

inline Node* RamDirectoryIndex::try_retain(RamNode& parent, std::string_view name, NodeType* type) const
{
    const auto position = table[bucket(name)];
    if (!position || !parent.lock_.try_lock())
    {
        return nullptr;
    }
    auto* result = retain_locked(parent, position, type);
    if (result && parent.index_hits_ == indexed)
    {
        parent.index_hits_ = used;
    }
    parent.lock_.unlock();
    return result;
}

inline Node* RamDirectoryIndex::try_retain_for_change(RamNode& parent, std::string_view name, NodeType* type)
{
    // Keep an existing index alive under the parent lock for this short walk.
    if (!parent.lock_.try_lock())
    {
        return nullptr;
    }
    auto* index = parent.index_.load(std::memory_order_acquire);
    const auto position = index ? index->table[index->bucket(name)] : 0;
    auto* result = position ? index->retain_locked(parent, position, type) : nullptr;
    parent.lock_.unlock();
    return result;
}

inline Node* RamDirectoryIndex::retain_locked(RamNode& parent, u8 position, NodeType* type) const
{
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
            if (type)
            {
                *type = child->metadata_.type;
            }
            result = child;
        }
        child->lock_.unlock();
    }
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
