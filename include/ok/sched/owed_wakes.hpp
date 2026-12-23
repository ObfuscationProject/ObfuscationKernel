#pragma once

#include "ok/core/types.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/smp.hpp"

#include <array>
#include <atomic>

namespace ok::sched
{

// Wakes a producer owes (spec 4.10, the exact poll audit). A producer that
// makes a wait channel's condition true commits under the lock that guards
// the condition and wakes the channel after releasing it (spec 4.3 A2). In
// between, a reader of the condition sees readiness that no wake reported
// yet, although one is on its way. So that the poll audit can tell that
// window from a lost wake, such a producer marks the channel (reason, key)
// here before its commit becomes visible, that is, before it releases the
// condition's lock, and settles the mark only after wake_waiters returned.
//
// Each CPU owns its slots and is their only writer; the producer never
// leaves its CPU between the mark and the settle (no step boundary lies in
// between). Any CPU reads them. A slot is one word: (reason + 1) above 27
// key bits, 0 when free. A key wider than 27 bits is compared on its low
// bits only: a collision can only hide a lost wake, never invent one.
// A CPU that runs out of slots counts an overflow, which makes every channel
// read as owed until it is settled.
class OwedWakes final
{
public:
    static constexpr usize slots_per_cpu = 8;
    static constexpr u32 key_bits = 27;
    static constexpr u32 key_mask = (u32{1} << key_bits) - 1;
    static constexpr u8 overflow_slot = 0xfe;
    static constexpr u8 no_slot = 0xff;

    struct Mark
    {
        u8 cpu{no_slot};
        u8 slot{no_slot};
    };

    [[nodiscard]] static constexpr u32 encode(u8 reason, u64 key) noexcept
    {
        return (static_cast<u32>(reason + 1u) << key_bits) | (static_cast<u32>(key) & key_mask);
    }

    // On the producer's CPU, under the lock of the condition it changes and
    // before the commit's stores: the fence orders the mark before them, for
    // a reader that reads the condition without that lock (a UNIX
    // listener's queue count), which issues reader_fence() between its
    // condition reads and owed().
    [[nodiscard]] Mark owe(u8 reason, u64 key) noexcept
    {
        const auto cpu = smp::current_cpu();
        if (cpu >= smp::max_cpus)
        {
            return {};
        }
        auto& own = cpus_[cpu];
        const u32 word = encode(reason, key);
        for (usize slot = 0; slot < slots_per_cpu; ++slot)
        {
            if (own.slots[slot].load(std::memory_order_relaxed) == 0)
            {
                own.slots[slot].store(word, std::memory_order_relaxed);
                std::atomic_thread_fence(std::memory_order_seq_cst);
                return {static_cast<u8>(cpu), static_cast<u8>(slot)};
            }
        }
        return owe_overflow();
    }

    // Every channel reads as owed until this mark settles.
    [[nodiscard]] Mark owe_overflow() noexcept
    {
        const auto cpu = smp::current_cpu();
        if (cpu >= smp::max_cpus)
        {
            return {};
        }
        auto& own = cpus_[cpu];
        own.overflow.store(own.overflow.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_seq_cst);
        return {static_cast<u8>(cpu), overflow_slot};
    }

    // Between a reader's reads of a condition and its owed() calls.
    static void reader_fence() noexcept
    {
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }

    // After wake_waiters for the channel returned.
    void settle(Mark mark) noexcept
    {
        if (mark.cpu >= smp::max_cpus)
        {
            return;
        }
        auto& own = cpus_[mark.cpu];
        if (mark.slot == overflow_slot)
        {
            own.overflow.store(own.overflow.load(std::memory_order_relaxed) - 1, std::memory_order_release);
        }
        else if (mark.slot < slots_per_cpu)
        {
            own.slots[mark.slot].store(0, std::memory_order_release);
        }
    }

    // Whether some CPU owes a wake on (reason, key).
    [[nodiscard]] bool owed(u8 reason, u64 key) const noexcept
    {
        const u32 word = encode(reason, key);
        for (const auto& cpu : cpus_)
        {
            if (cpu.overflow.load(std::memory_order_acquire) != 0)
            {
                return true;
            }
            for (const auto& slot : cpu.slots)
            {
                if (slot.load(std::memory_order_acquire) == word)
                {
                    return true;
                }
            }
        }
        return false;
    }

    // Marks held now, over every CPU (hosted models and audits of the table).
    [[nodiscard]] usize outstanding() const noexcept
    {
        usize count = 0;
        for (const auto& cpu : cpus_)
        {
            count += cpu.overflow.load(std::memory_order_acquire);
            for (const auto& slot : cpu.slots)
            {
                count += slot.load(std::memory_order_acquire) != 0;
            }
        }
        return count;
    }

private:
    struct alignas(64) Cpu
    {
        std::array<std::atomic<u32>, slots_per_cpu> slots{};
        std::atomic<u32> overflow{};
    };

    std::array<Cpu, smp::max_cpus> cpus_{};
};

// The marks of one producer call, settled together when it goes out of
// scope: declare it before the condition's lock scope, in a scope that also
// holds the wake_waiters calls it covers, so that it outlives them.
class OwedWakeBatch final
{
public:
    static constexpr usize capacity = 6;

    explicit OwedWakeBatch(OwedWakes& table) noexcept
        : table_(table)
    {
    }

    ~OwedWakeBatch()
    {
        for (usize index = 0; index < count_; ++index)
        {
            table_.settle(marks_[index]);
        }
        if (overflow_.cpu != OwedWakes::no_slot)
        {
            table_.settle(overflow_);
        }
    }

    OwedWakeBatch(const OwedWakeBatch&) = delete;
    OwedWakeBatch& operator=(const OwedWakeBatch&) = delete;

    void owe(u8 reason, u64 key) noexcept
    {
        if (count_ < capacity)
        {
            marks_[count_++] = table_.owe(reason, key);
        }
        // More channels than any call wakes today: every channel reads as
        // owed until this batch settles.
        else if (overflow_.cpu == OwedWakes::no_slot)
        {
            overflow_ = table_.owe_overflow();
        }
    }

private:
    OwedWakes& table_;
    std::array<OwedWakes::Mark, capacity> marks_{};
    OwedWakes::Mark overflow_{};
    usize count_{};
};

} // namespace ok::sched
