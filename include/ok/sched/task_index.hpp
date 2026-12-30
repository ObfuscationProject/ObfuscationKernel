#pragma once
#include "ok/sched/slot_indices.hpp"
#include "ok/smp/smp.hpp"

#include <array>
#include <atomic>
#include <optional>

namespace ok::sched
{
// The summary skips empty words. Only a snapshot of the summary and the
// current word is needed: a caller still validates the lifecycle at each hit.
template <usize Size>
class TaskBits
{
    static_assert(Size && Size <= 1024 && Size % 32 == 0);
    static constexpr u32 all = ~u32{} >> (32 - Size / 32);

public:
    class Range
    {
    public:
        Range() = default;

        explicit Range(usize limit)
            : Range(nullptr, 0, limit)
        {
        }

        Range(const TaskBits* bits, usize first, usize limit)
            : bits_(bits)
            , first_(first)
            , limit_(limit)
        {
            if (first >= limit)
            {
                return;
            }
            summary_ = SlotIndices{bits ? bits->summary_.load(std::memory_order_acquire) : all}
                           .from(first / 32)
                           .before((limit + 31) / 32);
            advance();
        }

        Range begin() const
        {
            return *this;
        }

        Range end() const
        {
            return {};
        }

        bool operator==(const Range& other) const
        {
            return word_ == other.word_ && (word_ == word_.end() || base_ == other.base_);
        }

        usize operator*() const
        {
            return base_ + *word_;
        }

        Range& operator++()
        {
            ++word_;
            advance();
            return *this;
        }

        Range from(usize first) const
        {
            return {bits_, first, limit_};
        }

        Range before(usize limit) const
        {
            return {bits_, first_, limit < limit_ ? limit : limit_};
        }

    private:
        void advance()
        {
            while (word_ == word_.end() && summary_ != summary_.end())
            {
                const auto i = *summary_;
                ++summary_;
                base_ = i * 32;
                word_ = SlotIndices{
                    bits_ ? bits_->words_[i].load(std::memory_order_acquire) : ~u32{}
                }.before(limit_ - base_);
                if (first_ > base_)
                {
                    word_ = word_.from(first_ - base_);
                }
            }
        }

        const TaskBits* bits_{};
        usize first_{}, limit_{}, base_{};
        SlotIndices summary_{}, word_{};
    };

    Range indices() const
    {
        return {this, 0, Size};
    }

    [[nodiscard]] bool test(usize index) const
    {
        return (words_[index / 32].load(std::memory_order_acquire) >> (index % 32)) & 1;
    }

    // Mutations are serialized by the directory writer or the kernel lock.
    void set(usize index, bool present)
    {
        const auto i = index / 32;
        const auto bit = u32{1} << (index % 32);
        auto word = words_[i].load(std::memory_order_relaxed);
        word = present ? word | bit : word & ~bit;
        words_[i].store(word, std::memory_order_release);
        auto summary = summary_.load(std::memory_order_relaxed);
        summary_.store(word ? summary | (u32{1} << i) : summary & ~(u32{1} << i), std::memory_order_release);
    }

    // Reserved slots include embryos and pinned reaps.
    std::optional<usize> next_free(usize start) const
    {
        auto i = start / 32;
        auto free = SlotIndices{~words_[i].load()}.from(start % 32);
        if (free != free.end())
        {
            return i * 32 + *free;
        }
        SlotIndices available{all & ~full_};
        if (available == available.end())
        {
            return {};
        }
        const auto later = available.from(i + 1);
        i = *(later == later.end() ? available : later);
        return i * 32 + *SlotIndices{~words_[i].load()};
    }

    void reserve(usize index, bool used)
    {
        set(index, used);
        const auto bit = u32{1} << (index / 32);
        if (words_[index / 32].load() == ~u32{})
        {
            full_ |= bit;
        }
        else
        {
            full_ &= ~bit;
        }
    }

private:
    std::array<std::atomic<u32>, Size / 32> words_{};
    std::atomic<u32> summary_{};
    u32 full_{};
};

// A PID is the leader's TID. One chain per hash bucket indexes both.
// Readers follow only permanent words. A concurrent unlink and reuse can
// redirect a chain, so retry a miss if the writer changed it.
template <usize Processes, usize Threads>
class TaskIndex
{
    static constexpr usize count = Processes * Threads;
    using Word = std::atomic<u32>;

    struct Node
    {
        Word id{}, next{};
    };

    class Write
    {
    public:
        explicit Write(TaskIndex& index)
            : index_(index)
            , guard_(index.lock_)
        {
            index_.sequence_.store(index_.sequence_.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_release);
        }

        ~Write()
        {
            index_.sequence_.store(index_.sequence_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
        }

    private:
        TaskIndex& index_;
        smp::ScopedSpinLock guard_;
    };

public:
    std::optional<usize> claim(usize first)
    {
        const smp::ScopedSpinLock guard(lock_);
        auto slot = reserved_.next_free(first);
        if (slot)
        {
            reserved_.reserve(*slot, true);
        }
        return slot;
    }

    bool full()
    {
        const smp::ScopedSpinLock guard(lock_);
        return !reserved_.next_free(0);
    }

    auto occupied() const
    {
        return occupied_.indices();
    }

    void install(usize index, u32 id)
    {
        Write write(*this);
        unlink(index);
        auto& head = heads_[id % count];
        auto& node = nodes_[index];
        node.next.store(head.load(std::memory_order_relaxed), std::memory_order_release);
        node.id.store(id, std::memory_order_release);
        head.store(index + 1, std::memory_order_release);
        if (index % Threads == 0)
        {
            occupied_.set(index / Threads, true);
        }
    }

    void erase(usize index)
    {
        Write write(*this);
        unlink(index);
    }

    void release(usize slot)
    {
        Write write(*this);
        for (usize i = slot * Threads; i < (slot + 1) * Threads; ++i)
        {
            unlink(i);
        }
        occupied_.set(slot, false);
        reserved_.reserve(slot, false);
    }

    std::optional<u32> lookup(u64 id) const
    {
        if (!id || id > ~u32{})
        {
            return {};
        }
        for (;;)
        {
            const auto before = sequence_.load(std::memory_order_acquire);
            auto link = heads_[static_cast<u32>(id) % count].load(std::memory_order_acquire);
            while (link)
            {
                const auto& node = nodes_[link - 1];
                if (node.id.load(std::memory_order_acquire) == id)
                {
                    return link - 1;
                }
                link = node.next.load(std::memory_order_acquire);
                if (sequence_.load(std::memory_order_relaxed) != before)
                {
                    break;
                }
            }
            std::atomic_thread_fence(std::memory_order_acquire);
            if (!(before & 1) && sequence_.load(std::memory_order_relaxed) == before)
            {
                return {};
            }
        }
    }

private:
    void unlink(usize index)
    {
        auto& node = nodes_[index];
        const auto id = node.id.load(std::memory_order_relaxed);
        if (!id)
        {
            return;
        }
        auto* link = &heads_[id % count];
        while (link->load(std::memory_order_relaxed) != index + 1)
        {
            link = &nodes_[link->load(std::memory_order_relaxed) - 1].next;
        }
        link->store(node.next.load(std::memory_order_relaxed), std::memory_order_release);
        node.id.store(0, std::memory_order_release);
    }

    smp::SpinLock lock_{};
    Word sequence_{};
    TaskBits<Processes> reserved_{}, occupied_{};
    std::array<Word, count> heads_{};
    std::array<Node, count> nodes_{};
};
} // namespace ok::sched
