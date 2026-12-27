#pragma once

#include "ok/smp/lock.hpp"

namespace ok::sched
{
// A callback that runs after a grace period (call_rcu).
struct RcuHead
{
    RcuHead* next{nullptr};
    void (*function)(RcuHead* head){nullptr};
    u64 target{0};
    u8 owner{0xff};
};

} // namespace ok::sched

namespace ok::smp
{
using sched::RcuHead;

// Per-CPU RCU reports.
struct alignas(64) RcuCpu
{
    std::atomic<usize> passes{0}; // Quiescent states passed (word-sized: no 64-bit atomics on 32-bit profiles).
    std::atomic<u32> idle{0};     // In an extended quiescent state (idle wait).
    std::atomic<u32> nesting{0};  // Read-side depth (this CPU only).
};

template <typename Platform>
class BasicRcu final
{
public:
    [[nodiscard]] bool reading() const
    {
        return rcu_cpus_[Platform::cpu()].nesting.load(std::memory_order_relaxed) != 0;
    }

    void read_lock()
    {
        rcu_cpus_[Platform::cpu()].nesting.fetch_add(1, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }

    void read_unlock()
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        rcu_cpus_[Platform::cpu()].nesting.fetch_sub(1, std::memory_order_relaxed);
    }

    // This CPU passed a quiescent state (outside every read-side section).
    void report_quiescent()
    {
        auto& cpu = rcu_cpus_[Platform::cpu()];
        if (cpu.nesting.load(std::memory_order_relaxed) != 0)
        {
            return;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.passes.fetch_add(1, std::memory_order_release);
    }

    // Around an idle wait: an extended quiescent state.
    void enter_idle()
    {
        auto& cpu = rcu_cpus_[Platform::cpu()];
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.idle.store(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void leave_idle()
    {
        auto& cpu = rcu_cpus_[Platform::cpu()];
        cpu.idle.store(0, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.passes.fetch_add(1, std::memory_order_release);
    }

    // Queues `head` to run function(head) after the next full grace period.
    void call_rcu(RcuHead& head, void (*function)(RcuHead*), u8 owner)
    {
        head.function = function;
        head.owner = owner;
        head.next = nullptr;
        RcuGuard guard(rcu_lock_);
        head.target = request_locked();
        ++rcu_callbacks_queued_;
        if (rcu_tail_ != nullptr)
        {
            rcu_tail_->next = &head;
        }
        else
        {
            rcu_head_ = &head;
        }
        rcu_tail_ = &head;
    }

    [[nodiscard]] u64 request_period()
    {
        RcuGuard guard(rcu_lock_);
        return request_locked();
    }

    [[nodiscard]] u64 barrier_target() const
    {
        RcuGuard guard(rcu_lock_);
        return rcu_callbacks_queued_;
    }

    [[nodiscard]] u64 callbacks_run() const
    {
        RcuGuard guard(rcu_lock_);
        return rcu_callbacks_run_;
    }

    [[nodiscard]] bool ready() const
    {
        RcuGuard guard(rcu_lock_);
        return rcu_ready_head_ != nullptr;
    }

    // Callbacks of `owner` that have not run yet (the loader's liveness check).
    [[nodiscard]] usize pending_callbacks(u8 owner) const
    {
        usize count = 0;
        RcuGuard guard(rcu_lock_);
        for (const auto* head = rcu_head_; head != nullptr; head = head->next)
        {
            count += head->owner == owner;
        }
        for (const auto* head = rcu_ready_head_; head != nullptr; head = head->next)
        {
            count += head->owner == owner;
        }
        return count + (executing_ && executing_owner_ == owner);
    }

    // Advances the grace-period state; any CPU may call it.
    bool poll_grace_period()
    {
        bool completed = false;
        {
            RcuGuard guard(rcu_lock_);
            if (rcu_active_ && period_passed_locked())
            {
                rcu_active_ = false;
                ++rcu_completed_;
                completed = true;
                // Callbacks whose period is over move to the ready list.
                while (rcu_head_ != nullptr && rcu_head_->target <= rcu_completed_)
                {
                    auto* head = rcu_head_;
                    rcu_head_ = head->next;
                    if (rcu_head_ == nullptr)
                    {
                        rcu_tail_ = nullptr;
                    }
                    head->next = nullptr;
                    if (rcu_ready_tail_ != nullptr)
                    {
                        rcu_ready_tail_->next = head;
                    }
                    else
                    {
                        rcu_ready_head_ = head;
                    }
                    rcu_ready_tail_ = head;
                }
            }
            if (!rcu_active_ && rcu_requested_ > rcu_completed_)
            {
                start_period_locked();
            }
        }
        return completed;
    }

    [[nodiscard]] u64 grace_periods() const
    {
        RcuGuard guard(rcu_lock_);
        return rcu_completed_;
    }

    template <typename Invoke>
    bool run_callbacks(Invoke invoke)
    {
        if (Platform::cpu() != 0)
        {
            return false;
        }
        bool ran = false;
        for (;;)
        {
            RcuHead* head;
            {
                RcuGuard guard(rcu_lock_);
                head = rcu_ready_head_;
                if (head == nullptr || executing_)
                {
                    break;
                }
                rcu_ready_head_ = head->next;
                if (rcu_ready_head_ == nullptr)
                {
                    rcu_ready_tail_ = nullptr;
                }
                head->next = nullptr;
                executing_ = true;
                executing_owner_ = head->owner;
            }
            // The callback can requeue or free its head.
            invoke(head->function, head);
            {
                RcuGuard guard(rcu_lock_);
                executing_ = false;
                ++rcu_callbacks_run_;
            }
            ran = true;
        }
        return ran;
    }

private:
    using RcuGuard = typename FineLock<LockRank::module_rcu>::Guard;

    // The grace period that starts after now: its number.
    u64 request_locked()
    {
        const u64 target = rcu_active_ ? rcu_completed_ + 2 : rcu_completed_ + 1;
        if (rcu_requested_ < target)
        {
            rcu_requested_ = target;
        }
        return target;
    }

    void start_period_locked()
    {
        rcu_active_ = true;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const u32 online = Platform::online_mask();
        for (usize cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            rcu_snapshot_[cpu] = rcu_cpus_[cpu].passes.load(std::memory_order_acquire);
            rcu_snapshot_idle_[cpu] =
                (online & (u32{1} << cpu)) == 0 || rcu_cpus_[cpu].idle.load(std::memory_order_relaxed) != 0;
        }
    }

    [[nodiscard]] bool period_passed_locked() const
    {
        const u32 online = Platform::online_mask();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (usize cpu = 0; cpu < smp::max_cpus; ++cpu)
        {
            if ((online & (u32{1} << cpu)) == 0 || rcu_snapshot_idle_[cpu])
            {
                continue;
            }
            if (rcu_cpus_[cpu].idle.load(std::memory_order_relaxed) != 0)
            {
                continue;
            }
            if (rcu_cpus_[cpu].passes.load(std::memory_order_acquire) == rcu_snapshot_[cpu])
            {
                return false;
            }
        }
        return true;
    }

    mutable FineLock<LockRank::module_rcu> rcu_lock_{};
    bool executing_{false};
    u8 executing_owner_{0xff};
    mutable std::array<RcuCpu, smp::max_cpus> rcu_cpus_{};
    std::array<usize, smp::max_cpus> rcu_snapshot_{};
    std::array<bool, smp::max_cpus> rcu_snapshot_idle_{};
    bool rcu_active_{false};
    u64 rcu_completed_{0};
    u64 rcu_requested_{0};
    u64 rcu_callbacks_queued_{0};
    u64 rcu_callbacks_run_{0};
    RcuHead* rcu_head_{nullptr};
    RcuHead* rcu_tail_{nullptr};
    RcuHead* rcu_ready_head_{nullptr};
    RcuHead* rcu_ready_tail_{nullptr};
};

struct RcuPlatform
{
    static CpuId cpu()
    {
        return current_cpu();
    }

    static u32 online_mask();
};

OK_KERNEL_STATE BasicRcu<RcuPlatform> rcu OK_KERNEL_STATE_INIT({});

// The task service supplies cooperative waits for the production domain.
Status synchronize_rcu();
Status rcu_barrier();

} // namespace ok::smp
