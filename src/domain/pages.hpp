#pragma once

#include "ok/memory/module_memory.hpp"
#include "window.hpp"

namespace ok::domain
{
// The buffers of a graphics driver: sets of single pages, each counted. The domain holds one
// reference, every mapping of a program and the native picture one more. Pages come zeroed and are
// module pages of the kernel's own account, since the fault path accepts only those.
// The caller serializes everything but `create` and `destroy`, which take their time.
class PageSets final
{
public:
    // 1 GiB. The list of a larger set would not fit into one page.
    static constexpr usize pages_max = usize{1} << 18, capacity = 4096;

    struct Set
    {
        u32 pages{}, references{};
        // Who asked for it, and the serial that makes an old number invalid.
        u32 user{}, serial{};
        // One page of addresses of pages of addresses.
        uptr* lists{};
        uptr view{};
        bool owned{};
    };

    void bind(memory::ModuleMemory& memory)
    {
        memory_ = &memory;
        if (auto* frames = memory.frames())
        {
            limit_ = frames->total_frames() / 2;
        }
    }

    // What a user may still take. Half of the memory for all, a third for each, and two thirds of the numbers.
    [[nodiscard]] bool admits(u32 user, usize pages) const
    {
        usize own = pages, count{};
        for (const auto& set : sets_)
        {
            const bool his = set.references && set.user == user;
            own += his ? set.pages : 0;
            count += his;
        }
        return pages && pages <= pages_max && total_ + pages <= limit_ && own <= limit_ * 2 / 3
               && count < capacity * 2 / 3;
    }

    // Everything but the number. Null without memory.
    [[nodiscard]] uptr* create(usize pages) const
    {
        auto* lists = reinterpret_cast<uptr*>(page());
        for (usize i = 0; lists && i < pages; ++i)
        {
            auto& list = lists[i / per_page];
            if (!list)
            {
                list = page();
            }
            if (!list || !(reinterpret_cast<uptr*>(list)[i % per_page] = page()))
            {
                destroy(lists, pages);
                return nullptr;
            }
        }
        return lists;
    }

    void destroy(uptr* lists, usize pages) const
    {
        for (usize i = 0; i < pages; i += per_page)
        {
            const auto* list = reinterpret_cast<const uptr*>(lists[i / per_page]);
            for (usize j = 0; list && j < per_page; ++j)
            {
                drop(list[j]);
            }
            drop(lists[i / per_page]);
        }
        drop(reinterpret_cast<uptr>(lists));
    }

    // Zero when there are too many sets.
    [[nodiscard]] u32 add(uptr* lists, usize pages, u32 user)
    {
        for (u32 i = 1; i < capacity; ++i)
        {
            auto& set = sets_[next_ = next_ % (capacity - 1) + 1];
            if (!set.references)
            {
                const u32 serial = (set.serial + 1) % (LL_SET_MAX / capacity);
                set = {static_cast<u32>(pages), 1, user, serial, lists, 0, true};
                total_ += pages;
                return serial * capacity + next_;
            }
        }
        return 0;
    }

    // Null for a number that the domain does not own.
    [[nodiscard]] Set* find(u64 number)
    {
        auto* set = &sets_[number % capacity];
        return number < LL_SET_MAX && set->owned && set->serial == number / capacity ? set : nullptr;
    }

    [[nodiscard]] static uptr at(const Set& set, usize page)
    {
        return reinterpret_cast<const uptr*>(set.lists[page / per_page])[page % per_page];
    }

    struct Garbage
    {
        uptr* lists{};
        usize pages{};
    };

    // The caller destroys what comes back, without its lock.
    [[nodiscard]] Garbage put(Set& set)
    {
        if (--set.references)
        {
            return {};
        }
        const Garbage garbage{set.lists, set.pages};
        total_ -= set.pages;
        set = {.serial = set.serial};
        return garbage;
    }

    // The domain has ended. A device that was not reset may still write to its pages, so they are lost.
    [[nodiscard]] Garbage retire(usize index, bool lost)
    {
        auto& set = sets_[index];
        if (!set.owned)
        {
            return {};
        }
        set.owned = false;
        set.view = 0;
        return lost ? Garbage{} : put(set);
    }

    [[nodiscard]] usize total() const
    {
        return total_;
    }

    [[nodiscard]] uptr page() const
    {
        const auto frame = memory_->allocate_pages(memory::kernel_memory_slot, 0, memory::AllocationContext::kernel);
        return frame ? frame.value().address : 0;
    }

    void drop(uptr address) const
    {
        if (!address)
        {
            return;
        }
        if (const auto frame = memory_->page_of(address))
        {
            static_cast<void>(memory_->put_pages(frame.value()));
        }
    }

private:
    static constexpr usize per_page = LL_PAGE / sizeof(uptr);
    static_assert(pages_max <= per_page * per_page && capacity <= LL_SET_MAX);

    memory::ModuleMemory* memory_{};
    std::array<Set, capacity> sets_{};
    usize total_{}, limit_{};
    u32 next_{};
};
} // namespace ok::domain
