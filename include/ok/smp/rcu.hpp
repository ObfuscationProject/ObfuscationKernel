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

template <typename Platform>
class BasicRcu final
{
public:
    explicit constexpr BasicRcu(RcuState<Platform>& local_state)
        : state(local_state)
    {
    }

    RcuState<Platform>& state;

    bool read_lock(const char* site = __builtin_FUNCTION())
    {
        auto& cpu = state.local();
        const u32 depth = cpu.nesting.load(std::memory_order_relaxed);
        if (depth == ~u32{0})
        {
            state.violation(RcuCheck::depth, site);
            return false;
        }
#if defined(OK_LOCK_DEBUG)
        if (!reader_context(cpu, site))
        {
            return false;
        }
        if (depth == 0)
        {
            cpu.reader.store(site, std::memory_order_relaxed);
        }
#endif
        // Non-preemptible, interrupts masked. Only this CPU writes its depth.
        cpu.nesting.store(depth + 1, std::memory_order_relaxed);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        return true;
    }

    void read_unlock(const char* site = __builtin_FUNCTION())
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        auto& cpu = state.local();
#if defined(OK_LOCK_DEBUG)
        if (!reader_context(cpu, site))
        {
            return;
        }
#endif
        const u32 depth = cpu.nesting.load(std::memory_order_relaxed);
        if (depth == 0)
        {
            state.violation(RcuCheck::depth, site);
            return;
        }
        cpu.nesting.store(depth - 1, std::memory_order_relaxed);
#if defined(OK_LOCK_DEBUG)
        if (depth == 1)
        {
            cpu.reader.store(nullptr, std::memory_order_relaxed);
        }
#endif
    }

    class ReadGuard
    {
    public:
        explicit ReadGuard(BasicRcu& domain, const char* site = __builtin_FUNCTION())
            : domain_(domain)
            , cpu_(Platform::cpu())
            , held_(domain.read_lock(site))
        {
        }

        ~ReadGuard()
        {
            if (held_ && cpu_ != Platform::cpu())
            {
                domain_.state.violation(RcuCheck::transition, "RCU guard migrated");
                return;
            }
            if (held_)
            {
                domain_.read_unlock("RCU guard release");
            }
        }

        ReadGuard(const ReadGuard&) = delete;
        ReadGuard& operator=(const ReadGuard&) = delete;

        template <typename T>
        [[nodiscard]] T* load(const std::atomic<T*>& pointer) const
        {
#if defined(OK_LOCK_DEBUG)
            if (cpu_ != Platform::cpu() || (held_ && !domain_.state.reading()))
            {
                domain_.state.violation(RcuCheck::transition, "invalid RCU guard load");
                return nullptr;
            }
#endif
            return held_ ? pointer.load(std::memory_order_acquire) : nullptr;
        }

    private:
        BasicRcu& domain_;
        CpuId cpu_;
        bool held_;
    };

    // This CPU passed a quiescent state (outside every read-side section).
    void report_quiescent()
    {
        auto& cpu = state.local();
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
        if (!state.outside(RcuCheck::transition, "enter_idle"))
        {
            return;
        }
        auto& cpu = state.local();
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.idle.store(1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    void leave_idle()
    {
        auto& cpu = state.local();
        cpu.idle.store(0, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        cpu.passes.fetch_add(1, std::memory_order_release);
    }

    // Queues `head` to run function(head) after the next full grace period.
    void call_rcu(RcuHead& head, void (*function)(RcuHead*), u8 owner = 0xff)
    {
        RcuGuard guard(rcu_lock_);
        if (!function || head.target != 0)
        {
            state.violation(RcuCheck::retire, "call_rcu");
            return;
        }
        head.function = function;
        head.owner = owner;
        head.next = nullptr;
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
                head->target = 0;
                executing_ = true;
                executing_owner_ = head->owner;
            }
            // The callback can requeue or free its head.
#if defined(OK_LOCK_DEBUG)
            state.local().callback = true;
#endif
            invoke(head->function, head);
#if defined(OK_LOCK_DEBUG)
            state.local().callback = false;
#endif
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

#if defined(OK_LOCK_DEBUG)
    bool reader_context(const RcuCpu& cpu, const char* site)
    {
        if (cpu.callback || cpu.idle.load(std::memory_order_relaxed) != 0
            || (cpu_mode(Platform::cpu()) & cpu_mode_top_half) != 0)
        {
            state.violation(RcuCheck::context, site);
            return false;
        }
        return true;
    }
#endif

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
            rcu_snapshot_[cpu] = state.cpus[cpu].passes.load(std::memory_order_acquire);
            rcu_snapshot_idle_[cpu] =
                (online & (u32{1} << cpu)) == 0 || state.cpus[cpu].idle.load(std::memory_order_relaxed) != 0;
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
            if (state.cpus[cpu].idle.load(std::memory_order_relaxed) != 0)
            {
                continue;
            }
            if (state.cpus[cpu].passes.load(std::memory_order_acquire) == rcu_snapshot_[cpu])
            {
                return false;
            }
        }
        return true;
    }

    mutable FineLock<LockRank::module_rcu> rcu_lock_{};
    bool executing_{false};
    u8 executing_owner_{0xff};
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

OK_KERNEL_STATE BasicRcu<RcuPlatform> rcu OK_KERNEL_STATE_INIT({rcu_state});

class RcuReadGuard final : public BasicRcu<RcuPlatform>::ReadGuard
{
public:
    explicit RcuReadGuard(const char* site = __builtin_FUNCTION())
        : ReadGuard(rcu, site)
    {
    }
};

template <typename T>
inline void rcu_publish(std::atomic<T*>& pointer, std::type_identity_t<T*> replacement)
{
    pointer.store(replacement, std::memory_order_release);
}

// The task service supplies cooperative waits for the production domain.
Status synchronize_rcu();
Status rcu_barrier();

} // namespace ok::smp
