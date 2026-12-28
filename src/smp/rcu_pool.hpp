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
    static constexpr usize max_charge = (Count < Limit / sizeof(T) ? Count : Limit / sizeof(T)) * sizeof(T);

    class Reservation final
    {
    public:
        Reservation(RcuPool& pool, bool optional)
            : pool_(pool)
            , value_(pool.claim(optional))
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
        return Reservation(*this, false);
    }

    [[nodiscard]] Reservation reserve_optional()
    {
        return Reservation(*this, true);
    }

    [[nodiscard]] usize charged_bytes() const
    {
        return charged_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool under_pressure() const
    {
        return charged_bytes() >= max_charge - max_charge / 4;
    }

    // Only from the callback of a removed publication.
    void reclaim(RcuHead* head)
    {
        release(*static_cast<T*>(head));
    }

private:
    T* claim(bool optional)
    {
        // Avoid contending with reclamation. Recheck after racing other builders.
        if (optional && under_pressure())
        {
            return nullptr;
        }
        ScopedSpinLock guard(lock_);
        const auto charged = charged_bytes();
        if (charged == max_charge || (optional && under_pressure()))
        {
            return nullptr;
        }
        for (usize i = 0; i < Count; ++i)
        {
            if (!used_[i])
            {
                used_[i] = true;
                charged_.store(charged + sizeof(T), std::memory_order_relaxed);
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
        charged_.store(charged_bytes() - sizeof(T), std::memory_order_relaxed);
    }

    SpinLock lock_{};
    std::atomic<usize> charged_{};
    std::array<bool, Count> used_{};
    std::array<T, Count> objects_{};
};
} // namespace ok::smp
