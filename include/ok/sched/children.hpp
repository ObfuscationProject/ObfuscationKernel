#pragma once
#include "ok/sched/run_queue.hpp"

namespace ok::sched
{
// There is one parent link per child. During adoption the old and new
// lists can coexist until all notifications have been delivered.
template <usize Capacity>
class ChildLinks
{
    struct Link
    {
        ProcessId pid{};
        u32 next{};
    };

    std::array<Link, 2 * Capacity> links_{};
    u32 used_{}, free_{};

public:
    class List
    {
        ChildLinks* pool_{};
        u32 head_{}, tail_{}, count_{};

    public:
        void bind(ChildLinks& pool)
        {
            pool_ = &pool;
        }

        struct Iterator
        {
            const ChildLinks* pool{};
            u32 link{};

            ProcessId operator*() const
            {
                return pool->links_[link - 1].pid;
            }

            Iterator& operator++()
            {
                link = pool->links_[link - 1].next;
                return *this;
            }

            bool operator==(const Iterator&) const = default;
        };

        Iterator begin() const
        {
            return {pool_, head_};
        }

        Iterator end() const
        {
            return {pool_, 0};
        }

        usize size() const
        {
            return count_;
        }

        bool full() const
        {
            return count_ == Capacity;
        }

        bool empty() const
        {
            return !count_;
        }

        ProcessId operator[](usize pos) const
        {
            auto i = begin();
            while (pos--)
            {
                ++i;
            }
            return *i;
        }

        Status push_back(ProcessId pid)
        {
            if (!pool_ || full() || (!pool_->free_ && pool_->used_ == 2 * Capacity))
            {
                return Status::overflow("child links exhausted");
            }
            auto slot = pool_->free_;
            if (slot)
            {
                pool_->free_ = pool_->links_[slot - 1].next;
            }
            else
            {
                slot = ++pool_->used_;
            }
            pool_->links_[slot - 1] = {pid, 0};
            if (tail_)
            {
                pool_->links_[tail_ - 1].next = slot;
            }
            else
            {
                head_ = slot;
            }
            tail_ = slot;
            ++count_;
            return {};
        }

        Status erase_at(usize pos)
        {
            if (pos >= count_)
            {
                return Status::invalid_argument("invalid child position");
            }
            u32 previous = 0;
            auto* next = &head_;
            while (pos--)
            {
                previous = *next;
                next = &pool_->links_[previous - 1].next;
            }
            const auto slot = *next;
            auto& link = pool_->links_[slot - 1];
            *next = link.next;
            if (tail_ == slot)
            {
                tail_ = previous;
            }
            link.next = pool_->free_;
            pool_->free_ = slot;
            --count_;
            return {};
        }

        void clear()
        {
            while (count_)
            {
                static_cast<void>(erase_at(0));
            }
        }
    };
};
} // namespace ok::sched
