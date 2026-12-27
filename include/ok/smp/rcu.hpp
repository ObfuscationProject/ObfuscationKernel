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

template <RcuPolicy Platform, usize Owners = 0>
class BasicRcu final
{
public:
    explicit constexpr BasicRcu(RcuState<Platform>& local_state)
        : state(local_state)
    {
    }

    RcuState<Platform>& state;

    [[nodiscard]] bool read_lock(const char* site = __builtin_FUNCTION())
    {
        auto& cpu = state.local();
        const u32 depth = cpu.nesting.load(std::memory_order_relaxed);
        if (depth == ~u32{0})
        {
            state.violation(RcuCheck::depth, site);
            return false;
        }
        if (!reader_context(cpu, site))
        {
            return false;
        }
#if defined(OK_LOCK_DEBUG)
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
        if (!reader_context(cpu, site))
        {
            return;
        }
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

    void report_quiescent(const char* site = __builtin_FUNCTION())
    {
        state.report(site);
    }

    // Called on the target, after identity validation and before kernel work.
    bool join()
    {
        const auto cpu = Platform::cpu();
        RcuGuard guard(rcu_lock_);
        auto& self = state.local();
        if (cpu == 0 || self.joined || state.reading() || !state.active() || self.incarnation == ~u64{0})
        {
            state.violation(RcuCheck::hotplug, "RCU join");
            return false;
        }
        ++self.incarnation;
        state.report();
        self.joined = true;
        participants_ |= u32{1} << cpu;
        return true;
    }

    // Only the target can discharge its obligation. Neither a remote mask
    // change nor a timed-out stop proves that the last reader has left.
    bool depart()
    {
        const auto cpu = Platform::cpu();
        RcuGuard guard(rcu_lock_);
        auto& self = state.local();
        if (cpu == 0 || !self.joined || state.reading() || !state.active())
        {
            state.violation(RcuCheck::hotplug, "RCU departure");
            return false;
        }
        state.report();
        const auto bit = u32{1} << cpu;
        participants_ &= ~bit;
        waiting_ &= ~bit;
        self.joined = false;
        return true;
    }

    // Admission and enqueue share the coordinator. Never consult a loader
    // record that could already belong to a newer module.
    void set_owner_generation(usize slot, u32 generation)
    {
        RcuGuard guard(rcu_lock_);
        if (slot >= Owners || (generation && owner_generations_[slot]))
        {
            __builtin_trap();
        }
        owner_generations_[slot] = generation;
    }

    // Queues `head` to run function(head) after the next full grace period.
    void call_rcu(RcuHead& head, void (*function)(RcuHead*), u8 owner = 0xff, u32 generation = 0)
    {
        {
            RcuGuard guard(rcu_lock_);
            if constexpr (Owners != 0)
            {
                if (owner != 0xff && (owner >= Owners || !generation || owner_generations_[owner] != generation))
                {
                    state.violation(RcuCheck::retire, "closed RCU owner");
                    return;
                }
            }
            if (!function || head.target != 0)
            {
                state.violation(RcuCheck::retire, "call_rcu");
                return;
            }
            head.function = function;
            head.owner = owner;
            head.next = nullptr;
            head.target = request_locked();
            if (rcu_callbacks_queued_ == ~u64{0})
            {
                __builtin_trap();
            }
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
        if constexpr (Platform::concurrent)
        {
            if (Platform::cpu() != 0)
            {
                Platform::kick();
            }
        }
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

    [[nodiscard]] bool participating(CpuId cpu) const
    {
        RcuGuard guard(rcu_lock_);
        return cpu < rcu_snapshot_.size() && (participants_ & (u32{1} << cpu));
    }

    [[nodiscard]] bool work_pending() const
    {
        RcuGuard guard(rcu_lock_);
        return rcu_requested_ != rcu_completed_ || rcu_ready_head_ != nullptr;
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
#if defined(OK_LOCK_DEBUG)
        RcuStall stall{};
#endif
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
#if defined(OK_LOCK_DEBUG)
            else if (rcu_active_ && waiting_)
            {
                const auto now = Platform::now_ns();
                if (now >= started_ && now - started_ >= warning_after_)
                {
                    for (CpuId cpu = 0; cpu < rcu_snapshot_.size(); ++cpu)
                    {
                        if (!(waiting_ & (u32{1} << cpu)))
                        {
                            continue;
                        }
                        const auto& self = state.cpus[cpu];
                        stall = {
                            rcu_completed_ + 1,
                            now - started_,
                            cpu,
                            self.nesting.load(std::memory_order_relaxed),
                            self.reader.load(std::memory_order_relaxed),
                            self.last_checkpoint.load(std::memory_order_relaxed)
                        };
                        break;
                    }
                    warning_after_ = stall.elapsed_ns < 1'000'000'000 ? 1'000'000'000 : ~u64{0};
                }
            }
#endif
        }
#if defined(OK_LOCK_DEBUG)
        if constexpr (requires { Platform::report_stall(stall); })
        {
            if (stall.period)
            {
                Platform::report_stall(stall);
            }
        }
#endif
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
        if (Platform::cpu() != 0 || state.reading() || !state.active())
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
            state.local().callback = true;
            invoke(head->function, head);
            state.local().callback = false;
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
    using Coordinator =
        std::conditional_t<Platform::concurrent, RankedSpinLock<LockRank::module_rcu>, UpLock<LockRank::module_rcu>>;
    using RcuGuard = typename Coordinator::Guard;

    bool reader_context(const RcuCpu& cpu, const char* site)
    {
        if (cpu.callback || !state.active() || (Platform::cpu() != 0 && !cpu.joined)
            || (cpu_mode(Platform::cpu()) & cpu_mode_top_half) != 0)
        {
            state.violation(RcuCheck::context, site);
            return false;
        }
        return true;
    }

    // The grace period that starts after now: its number.
    u64 request_locked()
    {
        // Never turn an exhausted identity into a completed target.
        const u64 distance = rcu_active_ ? 2 : 1;
        if (rcu_completed_ > ~u64{0} - distance)
        {
            __builtin_trap();
        }
        const u64 target = rcu_completed_ + distance;
        if (rcu_requested_ < target)
        {
            rcu_requested_ = target;
        }
        return target;
    }

    void start_period_locked()
    {
#if defined(OK_LOCK_DEBUG)
        started_ = Platform::now_ns();
        warning_after_ = 100'000'000;
#endif
        rcu_active_ = true;
        waiting_ = participants_;
        for (usize cpu = 0; cpu < rcu_snapshot_.size(); ++cpu)
        {
            const auto bit = u32{1} << cpu;
            if (!(waiting_ & bit))
            {
                continue;
            }
            auto& passes = state.cpus[cpu].passes;
            if constexpr (Platform::concurrent)
            {
                // Publish removal to the next pass or extended-state exit.
                // If exit came first, this sample sees an active CPU.
                const auto value = passes.fetch_or(RcuCpu::sampled, std::memory_order_seq_cst);
                rcu_snapshot_[cpu] = value | RcuCpu::sampled;
                if (value & RcuCpu::mode_mask)
                {
                    waiting_ &= ~bit;
                }
            }
            else
            {
                rcu_snapshot_[cpu] = passes.load(std::memory_order_relaxed) | RcuCpu::sampled;
                passes.store(rcu_snapshot_[cpu], std::memory_order_relaxed);
            }
        }
    }

    [[nodiscard]] bool period_passed_locked()
    {
        for (usize cpu = 0; cpu < rcu_snapshot_.size(); ++cpu)
        {
            const auto bit = u32{1} << cpu;
            if ((waiting_ & bit) && state.cpus[cpu].passes.load(std::memory_order_acquire) != rcu_snapshot_[cpu])
            {
                waiting_ &= ~bit;
            }
        }
        return waiting_ == 0;
    }

    mutable Coordinator rcu_lock_{};
    std::array<u32, Owners> owner_generations_{};
    bool executing_{false};
    u8 executing_owner_{0xff};
    std::array<u32, RcuState<Platform>::capacity> rcu_snapshot_{};
    u32 participants_{1};
    u32 waiting_{};
#if defined(OK_LOCK_DEBUG)
    u64 started_{}, warning_after_{};
#endif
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

[[nodiscard]] bool rcu_join();
[[nodiscard]] bool rcu_depart();
[[nodiscard]] bool rcu_participating(CpuId cpu);
void rcu_report(const char* site = __builtin_FUNCTION());
void call_rcu(RcuHead& head, void (*function)(RcuHead*));

[[nodiscard]] CpuId rcu_guard_enter(const char* site);
[[nodiscard]] bool rcu_guard_valid(CpuId cpu);
void rcu_guard_leave(CpuId cpu);

class RcuReadGuard final
{
public:
    explicit RcuReadGuard(const char* site = __builtin_FUNCTION())
        : cpu_(rcu_guard_enter(site))
    {
    }

    ~RcuReadGuard()
    {
        rcu_guard_leave(cpu_);
    }

    RcuReadGuard(const RcuReadGuard&) = delete;
    RcuReadGuard& operator=(const RcuReadGuard&) = delete;

    template <typename T>
    [[nodiscard]] T* load(const std::atomic<T*>& pointer) const
    {
        return rcu_guard_valid(cpu_) ? pointer.load(std::memory_order_acquire) : nullptr;
    }

private:
    CpuId cpu_;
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
