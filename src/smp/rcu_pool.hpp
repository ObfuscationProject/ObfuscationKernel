#pragma once

#include "ok/smp/rcu.hpp"
#include "ok/smp/smp.hpp"

namespace ok::smp
{
// Each published object already owns its eventual retirement record and
// charge. Removal therefore needs neither allocation nor a grace-period wait.
template <typename T, usize Count, usize Limit>
requires std::derived_from<T, RcuHead>
class RcuPool final
{
    static_assert(Count && Limit <= 256 * 1024);

public:
    class Reservation final
    {
    public:
        explicit Reservation(RcuPool& pool)
            : pool_(pool)
            , value_(pool.claim())
        {
        }

        Reservation(const Reservation&) = delete;
        Reservation& operator=(const Reservation&) = delete;

        ~Reservation()
        {
            if (value_)
            {
                pool_.release(*value_);
            }
        }

        [[nodiscard]] T* get() const
        {
            return value_;
        }

        // Only the serialized writer publishes into an empty root.
        void publish(std::atomic<T*>& root)
        {
            if (!value_ || root.load(std::memory_order_relaxed))
            {
                __builtin_trap();
            }
            rcu_publish(root, value_);
            value_ = nullptr;
        }

    private:
        RcuPool& pool_;
        T* value_;
    };

    [[nodiscard]] Reservation reserve()
    {
        return Reservation(*this);
    }

    [[nodiscard]] usize charged_bytes() const
    {
        ScopedSpinLock guard(lock_);
        return charged_;
    }

    // Only from the callback of a removed publication.
    void reclaim(RcuHead* head)
    {
        release(*static_cast<T*>(head));
    }

private:
    T* claim()
    {
        ScopedSpinLock guard(lock_);
        if (sizeof(T) > Limit - charged_)
        {
            return nullptr;
        }
        for (usize i = 0; i < Count; ++i)
        {
            if (!used_[i])
            {
                used_[i] = true;
                charged_ += sizeof(T);
                return &objects_[i];
            }
        }
        return nullptr;
    }

    void release(T& value)
    {
        ScopedSpinLock guard(lock_);
        const auto index = static_cast<usize>(&value - objects_.data());
        if (!used_[index] || value.target)
        {
            __builtin_trap();
        }
        used_[index] = false;
        charged_ -= sizeof(T);
    }

    mutable SpinLock lock_{};
    usize charged_{};
    std::array<bool, Count> used_{};
    std::array<T, Count> objects_{};
};
} // namespace ok::smp
