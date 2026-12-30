#pragma once

#include "ok/arch/arch.hpp"
#include "ok/core/kernel_state.hpp"
#include "ok/core/types.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/smp.hpp"

#include <atomic>
#include <utility>

// Two volumes can share slots: namespaces or partitions of one device, or
// disks behind one host controller. A busy answer then only says that another
// request has to finish first, so it is waited out and never an I/O error. An
// absent or failed device must answer with any other error.
namespace ok::block
{
class SlotHolder;

struct Contention
{
    smp::SpinLock lock{}; // A leaf: nothing is called with it held.
    SlotHolder* holders{};
    std::atomic<u32> waiters{};
};

OK_KERNEL_STATE Contention contention OK_KERNEL_STATE_INIT({});

[[nodiscard]] constexpr bool refused(const Status& status) noexcept
{
    return status.code() == StatusCode::busy || status.code() == StatusCode::would_block;
}

namespace detail
{
// With the lock held, since i386 has no atomic addition.
inline void count_waiter(bool waits) noexcept
{
    const auto count = contention.waiters.load(std::memory_order_relaxed);
    contention.waiters.store(waits ? count + 1 : count - 1, std::memory_order_relaxed);
}
} // namespace detail

// A volume whose requests stay in flight while none of its code runs.
// Finished requests keep their slots until they are polled. On one CPU the
// owner cannot do that while another volume waits, so the waiter does.
class SlotHolder final : private NonCopyable
{
public:
    // The callback never waits. It does nothing while the volume is in use.
    using Poll = void (*)(void*);

    ~SlotHolder()
    {
        leave();
    }

    void join(Poll poll, void* context) noexcept
    {
        smp::ScopedSpinLock guard(contention.lock);
        if (!poll_)
        {
            next_ = contention.holders;
            contention.holders = this;
        }
        poll_ = poll;
        context_ = context;
    }

    void leave() noexcept
    {
        const smp::SpinningScope spinning;
        for (;;)
        {
            {
                smp::ScopedSpinLock guard(contention.lock);
                if (!poll_)
                {
                    return;
                }
                if (!polled_)
                {
                    auto** link = &contention.holders;
                    while (*link != this)
                    {
                        link = &(*link)->next_;
                    }
                    *link = next_;
                    poll_ = nullptr;
                    if (std::exchange(waits_, false))
                    {
                        detail::count_waiter(false);
                    }
                    return;
                }
            }
            smp::serve_while_spinning();
        }
    }

    // The volume's own serialization covers the flag.
    void wait(bool waits) noexcept
    {
        if (waits != waits_)
        {
            smp::ScopedSpinLock guard(contention.lock);
            if (poll_)
            {
                waits_ = waits;
                detail::count_waiter(waits);
            }
        }
    }

private:
    friend void poll_holders() noexcept;
    SlotHolder* next_{};
    Poll poll_{};
    void* context_{};
    bool polled_{}, waits_{};
};

inline void poll_holders() noexcept
{
    for (usize index = 0;; ++index)
    {
        SlotHolder* holder{};
        {
            smp::ScopedSpinLock guard(contention.lock);
            holder = contention.holders;
            for (usize i = 0; holder && i < index; ++i)
            {
                holder = holder->next_;
            }
            if (!holder)
            {
                return;
            }
            if (std::exchange(holder->polled_, true))
            {
                continue;
            }
        }
        holder->poll_(holder->context_);
        smp::ScopedSpinLock guard(contention.lock);
        holder->polled_ = false;
    }
}

// A request that needs the whole queue could otherwise wait for as long as
// another volume writes. Nobody owes us anything here, so the pause is short.
inline void make_way() noexcept
{
    if (!contention.waiters.load(std::memory_order_relaxed)) [[likely]]
    {
        return;
    }
    poll_holders();
    for (usize pass = 0; pass < 256 && contention.waiters.load(std::memory_order_relaxed); ++pass)
    {
        smp::serve_while_spinning();
        arch::ArchOperations::spin_pause();
    }
}

// One blocked caller. It holds no slot of its own.
class SlotWaiter final : private NonCopyable
{
public:
    SlotWaiter() noexcept
    {
        smp::ScopedSpinLock guard(contention.lock);
        detail::count_waiter(true);
    }

    ~SlotWaiter()
    {
        smp::ScopedSpinLock guard(contention.lock);
        detail::count_waiter(false);
    }

private:
    smp::SpinningScope spinning_{};
};

[[nodiscard]] inline bool refused(const Result<u64>& tag) noexcept
{
    return refused(tag.status());
}

// Repeats only a refused device request, which borrowed nothing. The
// caller's authority check may itself return busy and must never be retried.
template <typename Request, typename Check>
auto wait_out(Request request, Check before_retry) -> decltype(request())
{
    auto result = request();
    if (!refused(result)) [[likely]]
    {
        return result;
    }
    const SlotWaiter waiter;
    do
    {
        poll_holders();
        smp::serve_while_spinning();
        arch::ArchOperations::spin_pause();
        if (auto status = before_retry(); !status)
        {
            return status;
        }
        result = request();
    } while (refused(result));
    return result;
}

template <typename Request>
Status wait_out(Request request)
{
    return wait_out(std::move(request), [] { return Status{}; });
}
} // namespace ok::block
