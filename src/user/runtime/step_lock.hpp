#pragma once

// The native step's use of the big kernel lock (spec 1, 4.8 and 4.10), kept
// apart from the runtime so the hosted models (tests/host/step_lock_tests.cpp,
// tests/host/group_transition_tests.cpp) run the same code.
#include "ok/interrupt/platform.hpp"
#include "ok/smp/kernel_lock.hpp"

#include <concepts>

namespace ok::user::native
{
// How a step takes the lock it waits for: the runtime serves this CPU's
// device lines meanwhile (a holder may wait for one routed here).
template <typename A>
concept LockAcquire = requires {
    { A::take() } -> std::same_as<void>;
};

// The step's hold of the big kernel lock. The step starts without it and
// takes it only for work that still needs it: the housekeeping sweeps, a
// picked thread's locked resume or signal delivery, a trap that ends its
// process and a syscall whose bkl_required row is true. It is released
// before user entry. A caller that already holds it (the smp_unlocked=n arm,
// which forces every row, and the hosted step models) keeps it throughout;
// enter_unlocked then releases it for user mode, as before WP6.
template <LockAcquire Acquire>
class BasicStepLock final
{
public:
    BasicStepLock()
        : caller_(smp::kernel_lock.owned_by_current_cpu())
    {
    }

    ~BasicStepLock()
    {
        release();
    }

    BasicStepLock(const BasicStepLock&) = delete;
    BasicStepLock& operator=(const BasicStepLock&) = delete;

    [[nodiscard]] bool held() const
    {
        return caller_ || taken_;
    }

    [[nodiscard]] bool caller_held() const
    {
        return caller_;
    }

    // Whether this step took the lock at all (a free step did not).
    [[nodiscard]] bool used() const
    {
        return caller_ || ever_;
    }

    void take()
    {
        if (!held())
        {
            Acquire::take();
            taken_ = ever_ = true;
        }
        smp::bkl_mark_work();
    }

    // Takes the lock only if it is free.
    [[nodiscard]] bool try_take()
    {
        if (held())
        {
            return true;
        }
        if (!smp::bkl_try_lock())
        {
            return false;
        }
        taken_ = ever_ = true;
        return true;
    }

    // An acquisition made for a thread of `pid` (spec 4.8): true when a group
    // transition froze its group, so the thread skips its trap handling and
    // dispatch and leaves its CPU through put_prev.
    [[nodiscard]] bool take_for(u64 pid)
    {
        take();
        return smp::bkl_thread_frozen(pid);
    }

    void release()
    {
        if (!taken_)
        {
            return;
        }
        smp::bkl_unlock();
        taken_ = false;
    }

private:
    bool caller_{};
    bool taken_{};
    bool ever_{};
};

// The step's kernel-lock hold (step_lock.hpp), taken with the serving acquire.
struct ServingAcquire
{
    static void take()
    {
        interrupt::lock_kernel_serving_interrupts();
    }
};

using StepLock = BasicStepLock<ServingAcquire>;

// One CPU's turn at the housekeeping sweeps (spec 4.10): the kernel lock
// first (`wait` for CPU 0), then the
// try-only housekeeping token, so the token's holder always holds the lock
// and one CPU at a time sweeps. False when either is busy: the sweeps are
// skipped and CPU 0's next pass runs them.
class HousekeepingTurn final
{
public:
    template <typename Lock>
    HousekeepingTurn(Lock& lock, bool wait)
    {
        if (wait || lock.held())
        {
            lock.take();
        }
        else if (!lock.try_take())
        {
            return;
        }
        held_ = smp::housekeeping.try_lock();
    }

    ~HousekeepingTurn()
    {
        if (held_)
        {
            smp::housekeeping.unlock();
        }
    }

    HousekeepingTurn(const HousekeepingTurn&) = delete;
    HousekeepingTurn& operator=(const HousekeepingTurn&) = delete;

    [[nodiscard]] explicit operator bool() const
    {
        return held_;
    }

private:
    bool held_{};
};
} // namespace ok::user::native
