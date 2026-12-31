#pragma once

#include "ok/core/types.hpp"
#include "ok/smp/lock.hpp"

#include <atomic>

namespace ok::smp
{

// Class B gates (ok/smp/lock.hpp ranks below first_spin_rank): the holder may
// wait for a device, a user copy, a quiesce or a lower class B gate. The
// pattern of the ext4 operation gate and the description position guard:
//   - re-entry on the owning CPU returns Status::busy and takes nothing;
//   - entering while this CPU holds a class A lock counts class_asserts (I1);
//   - a waiter spins outside any lock with the CPU marked SPINNING and serves
//     its pending interrupts on every pass (serve_while_spinning), since the
//     holder may wait for a device line routed to the waiting CPU;
//   - the hold is order-checked and recorded at the gate's rank like a lock.
// UP builds need only flag swaps and ordinary loads and stores.

namespace detail
{
[[nodiscard]] constexpr u32 gate_owner(CpuId cpu) noexcept
{
    return static_cast<u32>(cpu) + 1;
}

#if defined(OK_HOSTED_LOCK_MODEL)
// Hosted race tests: called by a ServingGate holder just before it gives the
// gate back, so that a test can place another CPU's step there.
inline void (*hosted_gate_leaving)(LockRank){};
#endif

// Spins while `busy` holds, serving this CPU's interrupts.
template <typename Busy>
inline void gate_wait(Busy busy) noexcept
{
    while (busy())
    {
        serve_while_spinning();
        arch::ArchOperations::spin_pause();
    }
}
} // namespace detail

// One holder at a time.
template <LockRank Rank>
class ServingGate final
{
    static_assert(lock_class(Rank) == LockClass::serving, "a gate is a class B rank");

public:
    static constexpr LockRank rank = Rank;

    constexpr ServingGate() noexcept = default;
    ServingGate(const ServingGate&) = delete;
    ServingGate& operator=(const ServingGate&) = delete;

    [[nodiscard]] Status enter() noexcept
    {
        if (!check_class_wait("gate enter"))
        {
            return Status::denied("cannot wait for a gate in this context");
        }
        const auto cpu = current_cpu();
        if (owner_.load(std::memory_order_relaxed) == detail::gate_owner(cpu))
        {
            return Status::busy("gate re-entered on its owning CPU");
        }
        lock_debug_may_wait(this, Rank);
        if (!take(cpu))
        {
#if defined(OK_HOSTED_LOCK_TIMING) && defined(OK_HOSTED_LOCK_MODEL)
            const HostedLockWait timer(Rank);
#endif
            count_lock_contended(Rank, cpu);
            const SpinningScope spinning;
            do
            {
                detail::gate_wait([this] { return taken_.test(std::memory_order_relaxed); });
            } while (!take(cpu));
        }
        lock_debug_hold(this, Rank);
        return {};
    }

    // A nested scope borrows the outer hold. A refused acquisition cannot
    // return to a caller that has no way to propagate failure.
    [[nodiscard]] bool enter_scope() noexcept
    {
        if (owned_by_current_cpu())
        {
            return false;
        }
        if (!enter())
        {
            __builtin_trap();
        }
        return true;
    }

    // Never waits; false when the gate is held, here or elsewhere.
    [[nodiscard]] bool try_enter() noexcept
    {
        const auto cpu = current_cpu();
        if (owner_.load(std::memory_order_relaxed) == detail::gate_owner(cpu) || !take(cpu))
        {
            return false;
        }
        lock_debug_may_wait(this, Rank);
        lock_debug_hold(this, Rank);
        return true;
    }

    // For a CPU that may hold another gate of this rank. It never waits, so
    // the two need no order. The caller leaves this one first.
    [[nodiscard]] bool try_enter_peer() noexcept
    {
        const auto cpu = current_cpu();
        if (owner_.load(std::memory_order_relaxed) == detail::gate_owner(cpu) || !take(cpu))
        {
            return false;
        }
        lock_debug_hold(this, Rank);
        return true;
    }

    void leave() noexcept
    {
        const auto cpu = current_cpu();
        if (owner_.load(std::memory_order_relaxed) != detail::gate_owner(cpu))
        {
            if constexpr (lock_debug_enabled)
            {
                lock_rank_violation({LockViolationKind::not_owner, Rank, Rank, this, cpu});
            }
            return;
        }
#if defined(OK_HOSTED_LOCK_MODEL)
        if (detail::hosted_gate_leaving)
        {
            detail::hosted_gate_leaving(Rank);
        }
#endif
        lock_debug_release(this, Rank);
        owner_.store(0, std::memory_order_relaxed);
        taken_.clear(std::memory_order_release);
    }

    [[nodiscard]] bool owned_by_current_cpu() const noexcept
    {
        return owner_.load(std::memory_order_relaxed) == detail::gate_owner(current_cpu());
    }

    [[nodiscard]] bool held() const noexcept
    {
        return taken_.test(std::memory_order_relaxed);
    }

    // The holding CPU + 1, 0 when free (evidence and tests; it may change at once).
    [[nodiscard]] u32 owner() const noexcept
    {
        return owner_.load(std::memory_order_relaxed);
    }

    // Holds the gate for a scope when enter() succeeded; status() says why not.
    class Guard final
    {
    public:
        explicit Guard(ServingGate& gate) noexcept
            : gate_(gate)
            , status_(gate.enter())
        {
        }

        ~Guard()
        {
            if (status_)
            {
                gate_.leave();
            }
        }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

        [[nodiscard]] const Status& status() const noexcept
        {
            return status_;
        }

    private:
        ServingGate& gate_;
        Status status_;
    };

private:
    [[nodiscard]] bool take(CpuId cpu) noexcept
    {
        if (taken_.test(std::memory_order_relaxed) || taken_.test_and_set(std::memory_order_acquire))
        {
            return false;
        }
        owner_.store(detail::gate_owner(cpu), std::memory_order_relaxed);
        return true;
    }

    std::atomic_flag taken_{};
    std::atomic<u32> owner_{0};
};

// A reader normally writes only its own line. A writer closes admission
// with a ticket. Late readers queue too, so neither side can barge.
template <LockRank Rank>
class SharedGate final
{
    static_assert(lock_class(Rank) == LockClass::serving, "a gate is a class B rank");
    static_assert(max_cpus <= 32, "shared holders are a CPU mask");

public:
    static constexpr LockRank rank = Rank;

    constexpr SharedGate() noexcept = default;
    SharedGate(const SharedGate&) = delete;
    SharedGate& operator=(const SharedGate&) = delete;

    [[nodiscard]] Status enter_shared() noexcept
    {
        if (!check_class_wait("gate enter_shared"))
        {
            return Status::denied("cannot wait for a gate in this context");
        }
        const auto cpu = current_cpu();
        if (owned_by(cpu))
        {
            return Status::busy("shared gate re-entered on a holding CPU");
        }
        lock_debug_may_wait(this, Rank);
        if (!take_shared(cpu))
        {
            const auto ticket = enqueue();
            wait_for([&] { return turn_.load(std::memory_order_acquire) != ticket; });
            reader(cpu).store(true, std::memory_order_release);
            advance();
        }
        lock_debug_hold(this, Rank);
        return {};
    }

    void leave_shared() noexcept
    {
        const auto cpu = current_cpu();
        if (!reader(cpu).load(std::memory_order_relaxed))
        {
            if constexpr (lock_debug_enabled)
            {
                lock_rank_violation({LockViolationKind::not_owner, Rank, Rank, this, cpu});
            }
            return;
        }
        lock_debug_release(this, Rank);
        reader(cpu).store(false, std::memory_order_release);
    }

    [[nodiscard]] Status enter_exclusive() noexcept
    {
        if (!check_class_wait("gate enter_exclusive"))
        {
            return Status::denied("cannot wait for a gate in this context");
        }
        const auto cpu = current_cpu();
        if (owned_by(cpu))
        {
            return Status::busy("shared gate re-entered on a holding CPU");
        }
        lock_debug_may_wait(this, Rank);
        const auto ticket = enqueue();
        wait_for([&] { return turn_.load(std::memory_order_acquire) != ticket || has_readers(); });
        if constexpr (Rank == LockRank::signal || Rank == LockRank::net_service)
        {
            count_shared_writes(4);
        }
        writer_.store(detail::gate_owner(cpu), std::memory_order_relaxed);
        lock_debug_hold(this, Rank);
        return {};
    }

    void leave_exclusive() noexcept
    {
        const auto cpu = current_cpu();
        if (writer_.load(std::memory_order_relaxed) != detail::gate_owner(cpu))
        {
            if constexpr (lock_debug_enabled)
            {
                lock_rank_violation({LockViolationKind::not_owner, Rank, Rank, this, cpu});
            }
            return;
        }
        lock_debug_release(this, Rank);
        writer_.store(0, std::memory_order_relaxed);
        advance();
    }

    // Never wait; false when the mode is not available now.
    [[nodiscard]] bool try_enter_shared() noexcept
    {
        const auto cpu = current_cpu();
        if (owned_by(cpu) || !take_shared(cpu))
        {
            return false;
        }
        lock_debug_may_wait(this, Rank);
        lock_debug_hold(this, Rank);
        return true;
    }

    [[nodiscard]] bool try_enter_exclusive() noexcept
    {
        const auto cpu = current_cpu();
        if (owned_by(cpu) || !try_enqueue())
        {
            return false;
        }
        if (has_readers())
        {
            advance();
            return false;
        }
        if constexpr (Rank == LockRank::signal || Rank == LockRank::net_service)
        {
            count_shared_writes(4);
        }
        writer_.store(detail::gate_owner(cpu), std::memory_order_relaxed);
        lock_debug_may_wait(this, Rank);
        lock_debug_hold(this, Rank);
        return true;
    }

    // Held by this CPU, shared or exclusive.
    [[nodiscard]] bool owned_by_current_cpu() const noexcept
    {
        return owned_by(current_cpu());
    }

    [[nodiscard]] bool owned_exclusive_by_current_cpu() const noexcept
    {
        return writer_.load(std::memory_order_relaxed) == detail::gate_owner(current_cpu());
    }

    // CPUs holding it shared, as a mask.
    [[nodiscard]] u32 shared_holders() const noexcept
    {
        u32 mask = 0;
        for (CpuId cpu = 0; cpu < readers_.size(); ++cpu)
        {
            if (reader(cpu).load(std::memory_order_relaxed))
            {
                mask |= u32{1} << cpu;
            }
        }
        return mask;
    }

    [[nodiscard]] bool exclusive_held() const noexcept
    {
        return writer_.load(std::memory_order_relaxed) != 0;
    }

private:
    struct alignas(shared_smp_state ? 64 : 1) Reader
    {
        std::atomic<bool> active{};
    };

    auto& reader(CpuId cpu) const noexcept
    {
        return readers_[cpu].active;
    }

    bool owned_by(CpuId cpu) const noexcept
    {
        return reader(cpu).load(std::memory_order_relaxed)
               || writer_.load(std::memory_order_relaxed) == detail::gate_owner(cpu);
    }

    // SC pairs reader publication and the writer's ticket with their
    // opposite loads. They cannot both miss the other CPU's announcement.
    bool has_readers() const noexcept
    {
        for (auto& slot : readers_)
        {
            if (slot.active.load(std::memory_order_seq_cst))
            {
                return true;
            }
        }
        return false;
    }

    bool take_shared(CpuId cpu) noexcept
    {
        if (turn_.load(std::memory_order_relaxed) != next_.load(std::memory_order_relaxed))
        {
            return false;
        }
        reader(cpu).store(true, std::memory_order_seq_cst);
        const auto turn = turn_.load(std::memory_order_seq_cst);
        if (next_.load(std::memory_order_seq_cst) == turn)
        {
            return true;
        }
        reader(cpu).store(false, std::memory_order_release);
        return false;
    }

    u32 enqueue() noexcept
    {
        if constexpr (shared_smp_state)
        {
            return next_.fetch_add(1, std::memory_order_seq_cst);
        }
        const auto ticket = next_.load(std::memory_order_relaxed);
        next_.store(ticket + 1, std::memory_order_relaxed);
        return ticket;
    }

    bool try_enqueue() noexcept
    {
        auto turn = turn_.load(std::memory_order_acquire);
        if constexpr (shared_smp_state)
        {
            return next_.compare_exchange_strong(turn, turn + 1, std::memory_order_seq_cst);
        }
        if (next_.load(std::memory_order_relaxed) != turn)
        {
            return false;
        }
        next_.store(turn + 1, std::memory_order_relaxed);
        return true;
    }

    void advance() noexcept
    {
        turn_.store(turn_.load(std::memory_order_relaxed) + 1, std::memory_order_seq_cst);
    }

    template <typename Busy>
    void wait_for(Busy busy) noexcept
    {
        if (busy())
        {
#if defined(OK_HOSTED_LOCK_TIMING) && defined(OK_HOSTED_LOCK_MODEL)
            const HostedLockWait timer(Rank);
#endif
            count_lock_contended(Rank, current_cpu());
            const SpinningScope spinning;
            detail::gate_wait(busy);
        }
    }

    std::atomic<u32> next_{}, turn_{}, writer_{};
    mutable std::array<Reader, max_cpus> readers_{};
};

// A service transaction excludes all its independent owners. A local
// operation announces on this CPU's line, then takes its own object's lock.
template <LockRank Rank>
class ServiceDomain final
{
public:
    static constexpr LockRank rank = Rank;

    Status enter() noexcept
    {
        return gate_.enter_exclusive();
    }

    bool enter_scope() noexcept
    {
        if (owned_by_current_cpu())
        {
            return false;
        }
        if (!enter())
        {
            __builtin_trap();
        }
        return true;
    }

    bool try_enter() noexcept
    {
        return gate_.try_enter_exclusive();
    }

    void leave() noexcept
    {
#if defined(OK_HOSTED_LOCK_MODEL)
        if (detail::hosted_gate_leaving)
        {
            detail::hosted_gate_leaving(Rank);
        }
#endif
        gate_.leave_exclusive();
    }

    bool held() const noexcept
    {
        return gate_.exclusive_held() || gate_.shared_holders();
    }

    bool owned_by_current_cpu() const noexcept
    {
        return gate_.owned_exclusive_by_current_cpu();
    }

    // This CPU runs a transaction or a local operation.
    bool admitted_on_current_cpu() const noexcept
    {
        return gate_.owned_by_current_cpu();
    }

    class Local final
    {
    public:
        explicit Local(ServiceDomain& service)
            : gate_(service.gate_)
        {
            if (!gate_.enter_shared())
            {
                __builtin_trap();
            }
        }

        ~Local()
        {
            gate_.leave_shared();
        }

        Local(const Local&) = delete;
        Local& operator=(const Local&) = delete;

    private:
        SharedGate<Rank>& gate_;
    };

private:
    SharedGate<Rank> gate_{};
};
} // namespace ok::smp
