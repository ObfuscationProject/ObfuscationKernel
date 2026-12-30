#pragma once

#include "ok/core/lowest_bit.hpp"
#include "ok/sched/child_exit.hpp"
#include "ok/sched/signal_mask.hpp"

#include <array>

namespace ok::sched
{

// Owned sender, zero-payload SI_KERNEL, trusted child-completion or timer
// payload. Child status is separate from the packed wait word; a timer record
// carries its timer id, overrun count and the sigevent value word verbatim.
// No pointers are retained.
struct PendingSignalInfo
{
    u32 signal{};
    i32 code{};
    u32 sender_pid{};
    u32 sender_uid{};
    i32 child_status{};
    i32 timer{};
    i32 overrun{};
    u64 value{};
    constexpr bool operator==(const PendingSignalInfo&) const = default;

    // User records with other codes keep their code and errno in the
    // two timer words. They must never match a kernel timer or child.
    static constexpr i32 supplied = -2147483647 - 1;

    [[nodiscard]] constexpr bool queued_value() const
    {
        return code == -1 || code == supplied;
    }

    // SI_TIMER; MIPS numbers it -3 and keeps -2 for SI_ASYNCIO.
    [[nodiscard]] static constexpr i32 timer_code(u32 maximum_signal) noexcept
    {
        return maximum_signal == 128 ? -3 : -2;
    }

    [[nodiscard]] static constexpr i32 message_code(u32 maximum_signal) noexcept
    {
        return maximum_signal == 128 ? -4 : -3;
    }

    [[nodiscard]] constexpr bool valid(u32 maximum_signal) const noexcept
    {
        if ((maximum_signal != 64 && maximum_signal != 128) || !signal || signal > maximum_signal)
        {
            return false;
        }
        if (code == timer_code(maximum_signal))
        {
            return !sender_pid && !sender_uid && !child_status && timer >= 0 && overrun >= 0;
        }
        if (code == supplied)
        {
            return !child_status;
        }
        if (code == message_code(maximum_signal))
        {
            return sender_pid && sender_pid <= 0x7fffffffU && !timer && !overrun && !child_status;
        }
        if (code == -1)
        {
            return !timer && !overrun && !child_status; // SI_QUEUE
        }
        if (timer || overrun || value)
        {
            return false;
        }
        if (code == 0 || code == -6)
        {
            return child_status == 0;
        }
        if (code == 128)
        {
            return !sender_pid && !sender_uid && !child_status;
        }
        if (signal != (maximum_signal == 128 ? 18U : 17U) || !sender_pid || sender_pid > 0x7fffffffU)
        {
            return false;
        }
        return (code == 1 && child_status >= 0 && child_status <= 255)
               || ((code == 2 || code == 5 || code == 6) && child_status > 0
                   && static_cast<u32>(child_status) <= maximum_signal);
    }
};

template <u32 MaximumSignal, usize RealtimeCapacity = 32, u64 MaximumSequence = ~u64{0}>
class PendingSignals
{
    static_assert(MaximumSignal == 64 || MaximumSignal == 128);
    static_assert(RealtimeCapacity > 0);
    static_assert(MaximumSequence > 0);

public:
    constexpr PendingSignals() = default;
    PendingSignals(const PendingSignals&) = delete;
    PendingSignals& operator=(const PendingSignals&) = delete;
    PendingSignals(PendingSignals&&) = delete;
    PendingSignals& operator=(PendingSignals&&) = delete;

    struct Identity
    {
        u64 process{};
        u64 thread{};
        u64 generation{};
        constexpr bool operator==(const Identity&) const = default;
    };

    struct Delivery
    {
        Identity owner{};
        u64 sequence{};
        PendingSignalInfo info{};
        const PendingSignals* queue{};
        constexpr bool operator==(const Delivery&) const = default;
    };
    enum class Enqueue : u8
    {
        queued,
        coalesced,
        full,
        invalid
    };

    // Caller serializes access and supplies a non-reused task lifetime. Keep
    // this object at a stable address; fork receives an empty, separate queue.
    // Any reset drains work but never reuses ticket numbers, even after an
    // intervening owner. Exhaustion is permanent for this object's lifetime.
    [[nodiscard]] constexpr bool reset(Identity identity) noexcept
    {
        if (!identity.process || !identity.thread || !identity.generation)
        {
            return false;
        }
        owner_ = identity;
        normal_ = {};
        realtime_ = {};
        normal_mask_ = {};
        realtime_count_ = 0;
        return true;
    }

    constexpr void retire() noexcept
    {
        owner_ = {};
        normal_ = {};
        realtime_ = {};
        normal_mask_ = {};
        realtime_count_ = 0;
    }

    [[nodiscard]] constexpr Enqueue enqueue(PendingSignalInfo info)
    {
        if ((info.code != 0 && info.code != -6) || !info.valid(MaximumSignal))
        {
            return Enqueue::invalid;
        }
        return enqueue_checked(info);
    }

    [[nodiscard]] constexpr Enqueue enqueue_value(PendingSignalInfo info)
    {
        return info.queued_value() && info.valid(MaximumSignal) ? enqueue_checked(info) : Enqueue::invalid;
    }

    [[nodiscard]] constexpr Enqueue enqueue_message(PendingSignalInfo info)
    {
        return info.code == PendingSignalInfo::message_code(MaximumSignal) && info.valid(MaximumSignal)
                   ? enqueue_checked(info)
                   : Enqueue::invalid;
    }

    // Kernel callers only; no user-supplied siginfo or sender fields enter here.
    [[nodiscard]] constexpr Enqueue enqueue_kernel(u32 signal)
    {
        return enqueue_checked({signal, 128, 0, 0});
    }

    // Trusted timer expiry only. Each timer keeps at most one record queued;
    // a coalesced legacy signal did not queue this timer's record.
    [[nodiscard]] constexpr Enqueue enqueue_timer(u32 signal, i32 timer, i32 overrun, u64 value)
    {
        const PendingSignalInfo
            info{signal, PendingSignalInfo::timer_code(MaximumSignal), 0, 0, 0, timer, overrun, value};
        return info.valid(MaximumSignal) ? enqueue_checked(info) : Enqueue::invalid;
    }

    // Trusted lifecycle callers only. Generic sender enqueue still rejects
    // positive CLD codes; signal number and cause cannot be supplied as siginfo.
    [[nodiscard]] constexpr Enqueue enqueue_child_exit(ChildExitStatus status, u32 child_pid, u32 child_uid)
    {
        if (!status.valid(MaximumSignal))
        {
            return Enqueue::invalid;
        }
        const PendingSignalInfo
            info{MaximumSignal == 128 ? 18U : 17U, status.code(), child_pid, child_uid, status.status()};
        return info.valid(MaximumSignal) ? enqueue_checked(info) : Enqueue::invalid;
    }

private:
    [[nodiscard]] constexpr Enqueue enqueue_checked(PendingSignalInfo info)
    {
        if (!owner_.process || !info.signal || info.signal > MaximumSignal)
        {
            return Enqueue::invalid;
        }
        if (info.signal < 32 && normal_mask_.contains(info.signal))
        {
            return Enqueue::coalesced;
        }
        if ((info.signal >= 32 && realtime_count_ == RealtimeCapacity) || next_sequence_ == MaximumSequence)
        {
            return Enqueue::full;
        }
        Entry entry{++next_sequence_, info};
        if (info.signal < 32)
        {
            normal_[info.signal - 1] = entry;
            normal_mask_.set(info.signal);
        }
        else
        {
            realtime_[realtime_count_++] = entry;
        }
        return Enqueue::queued;
    }

public:
    [[nodiscard]] constexpr bool peek(const SignalMask& blocked, Delivery& out) const
    {
        // Linux next_signal prioritizes these signal numbers even when their
        // pending payload came from SI_USER/SI_TKILL. MIPS has BUS=10/SYS=12.
        constexpr u64 synchronous = (u64{1} << 3) | (u64{1} << 4) | (u64{1} << 7) | (u64{1} << 10)
                                    | (u64{1} << (MaximumSignal == 128 ? 9 : 6))
                                    | (u64{1} << (MaximumSignal == 128 ? 11 : 30));
        auto eligible = normal_mask_.words[0] & ~blocked.words[0];
        if (eligible & synchronous)
        {
            eligible &= synchronous;
        }
        if (eligible)
        {
            const auto& entry = normal_[lowest_bit(static_cast<u32>(eligible))];
            out = {owner_, entry.sequence, entry.info, this};
            return true;
        }
        usize chosen = realtime_count_;
        for (usize i = 0; i < realtime_count_; ++i)
        {
            if (!blocked.contains(realtime_[i].info.signal)
                && (chosen == realtime_count_ || realtime_[i].info.signal < realtime_[chosen].info.signal))
            {
                chosen = i;
            }
        }
        if (chosen == realtime_count_)
        {
            return false;
        }
        const auto& entry = realtime_[chosen];
        out = {owner_, entry.sequence, entry.info, this};
        return true;
    }

    // Commit only after frame construction succeeds. Removal elsewhere cannot
    // make a stale ticket consume its replacement or a different queue owner.
    [[nodiscard]] constexpr bool consume(const Delivery& ticket)
    {
        if (ticket.queue != this || ticket.owner != owner_ || !ticket.sequence || !ticket.info.signal
            || ticket.info.signal > MaximumSignal)
        {
            return false;
        }
        if (ticket.info.signal < 32)
        {
            auto& entry = normal_[ticket.info.signal - 1];
            if (!normal_mask_.contains(ticket.info.signal) || !matches(entry, ticket))
            {
                return false;
            }
            normal_mask_.set(ticket.info.signal, false);
            entry = {};
            return true;
        }
        for (usize i = 0; i < realtime_count_; ++i)
        {
            if (matches(realtime_[i], ticket))
            {
                erase_realtime(i);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] constexpr bool timer_queued(u32 signal, i32 timer) const noexcept
    {
        return find_timer(signal, timer) != nullptr;
    }

    // The owner refreshes the overrun its queued record will report; serialized
    // callers hold no delivery ticket across the update.
    constexpr bool refresh_timer(u32 signal, i32 timer, i32 overrun) noexcept
    {
        auto* entry = const_cast<Entry*>(find_timer(signal, timer));
        if (!entry || overrun < 0)
        {
            return false;
        }
        entry->info.overrun = overrun;
        return true;
    }

    // Cancellation can target a timer behind another same-number record.
    [[nodiscard]] constexpr bool peek_timer(Delivery& out, u32 signal = 0, i32 timer = -1) const noexcept
    {
        if (signal || timer != -1)
        {
            if (const auto* entry = find_timer(signal, timer))
            {
                out = {owner_, entry->sequence, entry->info, this};
                return true;
            }
            return false;
        }
        // Exec cancels every POSIX timer.
        const auto code = PendingSignalInfo::timer_code(MaximumSignal);
        for (const auto& entry : normal_)
        {
            if (entry.info.code == code)
            {
                out = {owner_, entry.sequence, entry.info, this};
                return true;
            }
        }
        for (usize i = 0; i < realtime_count_; ++i)
        {
            const auto& entry = realtime_[i];
            if (entry.info.code == code)
            {
                out = {owner_, entry.sequence, entry.info, this};
                return true;
            }
        }
        return false;
    }

    constexpr void discard_timer(u32 signal, i32 timer) noexcept
    {
        Delivery ticket;
        if (signal && peek_timer(ticket, signal, timer))
        {
            static_cast<void>(consume(ticket));
        }
    }

    constexpr void discard_timers() noexcept
    {
        Delivery ticket;
        while (peek_timer(ticket) && consume(ticket))
        {
        }
    }

    constexpr void discard(u32 signal) noexcept
    {
        if (!signal || signal > MaximumSignal)
        {
            return;
        }
        if (signal < 32)
        {
            normal_mask_.set(signal, false);
            normal_[signal - 1] = {};
        }
        else
        {
            for (usize i = 0; i < realtime_count_;)
            {
                if (realtime_[i].info.signal == signal)
                {
                    erase_realtime(i);
                }
                else
                {
                    ++i;
                }
            }
        }
    }

    [[nodiscard]] constexpr SignalMask pending_mask() const
    {
        auto mask = normal_mask_;
        for (usize i = 0; i < realtime_count_; ++i)
        {
            mask.set(realtime_[i].info.signal);
        }
        return mask;
    }

    [[nodiscard]] constexpr usize realtime_size() const
    {
        return realtime_count_;
    }

    [[nodiscard]] constexpr Identity identity() const
    {
        return owner_;
    }

    // Whether a signal may be queued, read without the queue's serialization
    // (the native step's hint, which takes the kernel lock to deliver): one
    // relaxed load per word on the 64-bit profiles that run several CPUs.
    // Generation also probes the ticket and posts to the running owner.
    [[nodiscard]] bool maybe_pending() const noexcept
    {
        return relaxed(normal_mask_.words[0]) != 0 || relaxed(realtime_count_) != 0;
    }

    template <typename T>
    [[nodiscard]] static T relaxed(const T& value) noexcept
    {
        if constexpr (sizeof(T) <= sizeof(void*))
        {
            return __atomic_load_n(&value, __ATOMIC_RELAXED);
        }
        else
        {
            return value;
        }
    }

private:
    // Queue identity belongs to an external ticket, not every stored signal.
    // No ticket points into these arrays; compaction never invalidates a ticket.
    struct Entry
    {
        u64 sequence{};
        PendingSignalInfo info{};
    };

    static_assert(sizeof(PendingSignalInfo) == (alignof(u64) == 8 ? 40 : 36));
    static_assert(sizeof(Entry) == (alignof(u64) == 8 ? 48 : 44));

    [[nodiscard]] static constexpr bool matches(const Entry& entry, const Delivery& ticket)
    {
        return entry.sequence == ticket.sequence && entry.info == ticket.info;
    }

    [[nodiscard]] constexpr const Entry* find_timer(u32 signal, i32 timer) const noexcept
    {
        const auto code = PendingSignalInfo::timer_code(MaximumSignal);
        if (!signal || signal > MaximumSignal)
        {
            return nullptr;
        }
        if (signal < 32)
        {
            const auto& entry = normal_[signal - 1];
            return normal_mask_.contains(signal) && entry.info.code == code && entry.info.timer == timer ? &entry
                                                                                                         : nullptr;
        }
        for (usize i = 0; i < realtime_count_; ++i)
        {
            if (realtime_[i].info.signal == signal && realtime_[i].info.code == code
                && realtime_[i].info.timer == timer)
            {
                return &realtime_[i];
            }
        }
        return nullptr;
    }

    constexpr void erase_realtime(usize at)
    {
        for (usize i = at + 1; i < realtime_count_; ++i)
        {
            realtime_[i - 1] = realtime_[i];
        }
        realtime_[--realtime_count_] = {};
    }

    Identity owner_{};
    u64 next_sequence_{};
    SignalMask normal_mask_{};
    std::array<Entry, 31> normal_{};
    std::array<Entry, RealtimeCapacity> realtime_{};
    usize realtime_count_{};
};

} // namespace ok::sched
