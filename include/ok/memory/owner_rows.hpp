#pragma once

#include "ok/core/types.hpp"
#include "ok/sched/task_index.hpp"

#include <array>
#include <atomic>
#include <new>
#include <type_traits>

namespace ok::memory
{
// Writers serialize membership changes. Readers recheck each owner.
template <usize Capacity>
class RowBits
{
public:
    void set_active(usize i, bool active)
    {
        const auto index = i / 32;
        const auto bit = u32{1} << (i % 32);
        const auto old = occupied_[index].load(std::memory_order_relaxed);
        const auto word = active ? old | bit : old & ~bit;
        occupied_[index].store(word, std::memory_order_release);
        if ((word == 0) != (old == 0))
        {
            populated_.set(index, word != 0);
        }
    }

    bool active(usize i) const
    {
        return i < Capacity && (occupied_[i / 32].load(std::memory_order_acquire) & (u32{1} << (i % 32)));
    }

    usize next(usize first) const
    {
        if (first < Capacity)
        {
            for (auto index : populated_.indices().from(first / 32))
            {
                auto slots = sched::SlotIndices{occupied_[index].load(std::memory_order_acquire)};
                if (index == first / 32)
                {
                    slots = slots.from(first % 32);
                }
                if (slots != slots.end())
                {
                    return index * 32 + *slots;
                }
            }
        }
        return Capacity;
    }

private:
    static constexpr usize words = (Capacity + 31) / 32;
    std::array<std::atomic<u32>, words> occupied_{};
    sched::TaskBits<(words + 31) / 32 * 32> populated_{};
};

// Storage is supplied before the owner is published. The caller serializes
// attachment and retirement; only the owner or its quiescer changes a field.
template <usize Capacity>
class OwnerRows
{
public:
    template <typename T>
    constexpr usize field()
    {
        static_assert(alignof(T) <= 64 && std::is_trivially_destructible_v<T>);
        bytes_ = (bytes_ + alignof(T) - 1) & ~(alignof(T) - 1);
        const auto offset = bytes_;
        bytes_ += sizeof(T);
        return offset;
    }

    usize bytes() const
    {
        return (bytes_ + 63) & ~usize{63};
    }

    usize pages() const
    {
        return (bytes_ + 4095) / 4096;
    }

    void set(usize i, uptr address)
    {
        attach(i, address);
        set_active(i, address != 0);
    }

    // Publication words outlive the lease that makes them iterable.
    void attach(usize i, uptr address)
    {
        rows_[i].store(address, std::memory_order_release);
    }

    uptr get(usize i) const
    {
        return rows_[i].load(std::memory_order_acquire);
    }

    void set_active(usize i, bool active)
    {
        active_.set_active(i, active);
    }

    usize next(usize first) const
    {
        return active_.next(first);
    }

private:
    usize bytes_{};
    std::array<std::atomic<uptr>, Capacity> rows_{};
    RowBits<Capacity> active_{};
};

template <typename T, usize Capacity>
class OwnerColumn
{
public:
    void bind(OwnerRows<Capacity>& rows)
    {
        rows_ = &rows;
        offset_ = rows.template field<T>();
    }

    void construct(uptr base) const
    {
        ::new (reinterpret_cast<void*>(base + offset_)) T{};
    }

    static constexpr usize size()
    {
        return Capacity;
    }

    usize next(usize first) const
    {
        return rows_ ? rows_->next(first) : Capacity;
    }

    bool present(usize index) const
    {
        return rows_ && index < Capacity && rows_->get(index);
    }

    T& operator[](usize index)
    {
        const auto base = rows_ && index < Capacity ? rows_->get(index) : 0;
        // Stale observations see an empty record. Writers own a live row.
        return base ? *reinterpret_cast<T*>(base + offset_) : empty_;
    }

    const T& operator[](usize i) const
    {
        return const_cast<OwnerColumn&>(*this)[i];
    }

    template <class Column>
    struct Cursor
    {
        Column* column;
        usize i;

        void advance()
        {
            i = column->next(i);
        }

        Cursor& operator++()
        {
            ++i;
            advance();
            return *this;
        }

        auto& operator*() const
        {
            return (*column)[i];
        }

        bool operator!=(const Cursor& end) const
        {
            return i < end.i;
        }
    };

    auto begin()
    {
        Cursor<OwnerColumn> it{this, 0};
        it.advance();
        return it;
    }

    auto end()
    {
        return Cursor<OwnerColumn>{this, Capacity};
    }

    auto begin() const
    {
        Cursor<const OwnerColumn> it{this, 0};
        it.advance();
        return it;
    }

    auto end() const
    {
        return Cursor<const OwnerColumn>{this, Capacity};
    }

private:
    OwnerRows<Capacity>* rows_{};
    usize offset_{};
    T empty_{};
};
} // namespace ok::memory
