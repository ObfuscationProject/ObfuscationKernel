#pragma once

// Fixed task storage (smp-scaling WP2, spec section 3). Process slots and the
// TCB slots inside them never move or compact, so a slot index plus a task id
// names a task for ever: ids are never reused. Readers that hold no lock see
// the slot's pid and lifecycle words; everything else in a slot is reached
// through a pin, through the caller's own CPU slot, or under the task table.

#include "ok/core/types.hpp"
#include "ok/sched/run_queue.hpp"
#include "ok/sched/task_index.hpp"
#include "ok/smp/lock.hpp"
#include "ok/smp/return_work.hpp"

#include <array>
#include <atomic>
#include <concepts>
#include <memory>
#include <optional>
#include <type_traits>

namespace ok::sched
{

inline constexpr usize max_processes = 1024;
inline constexpr usize max_threads_per_process = 32;
// A process block holds the first bank of TCBs. The others come with its
// ninth, seventeenth and twenty-fifth thread and stay until it is released.
inline constexpr usize thread_bank_slots = 8;
inline constexpr usize max_thread_slots = max_processes * max_threads_per_process;
// Every user thread needs an entry stack, and the pool leases this many.
inline constexpr usize max_user_threads = 8192;
inline constexpr u16 invalid_process_slot = 0xffff;
static_assert(max_processes < invalid_process_slot);
static_assert(max_threads_per_process % thread_bank_slots == 0 && max_user_threads <= max_thread_slots);
static_assert(max_thread_slots < invalid_thread_index);
using TaskDirectory = TaskIndex<max_processes, max_threads_per_process>;
using ProcessIndices = TaskBits<max_processes>::Range;

// A TCB slot: free (no record), embryo (being prepared by clone), live (a
// thread that has not exited) or exited (an exited thread's record, kept until
// the slot is reused). Only live threads run, wait or receive signals.
enum class ThreadSlotState : u8
{
    free,
    embryo,
    live,
    exited,
};

// A process slot's lifecycle. Lookups and ranges see [live, zombie]; a reaped
// slot that is still pinned stays reserved until its last pin goes.
enum class ProcessLifecycle : u32
{
    free,
    embryo,
    live,
    exiting,
    zombie,
    reaped,
};

[[nodiscard]] constexpr bool lifecycle_visible(ProcessLifecycle lifecycle)
{
    return lifecycle == ProcessLifecycle::live || lifecycle == ProcessLifecycle::exiting
           || lifecycle == ProcessLifecycle::zombie;
}

// The placement word of a thread that is neither on a CPU nor queued (the
// scheduler's no_cpu).
inline constexpr u32 no_cpu_word = 0xffff;

// Process run flags (ProcessSlot::run_flags): a job-control stop, a group
// transition that keeps the other threads off every CPU (frozen), and an exit
// that a thread of the group applies at its next pick (pending_exit).
enum class RunFlag : u32
{
    stopped = 1,
    frozen = 2,
    exiting = 4,
    pending_exit = 8,
};

// A group transition (spec 4.8): exec or exit_group, claimed by one thread of
// the process (or by no thread, 0, for an exit a CPU outside the group runs).
enum class GroupTransition : u8
{
    none,
    exec,
    exit,
};

// The status a pending exit ends the process with (exit code or signal).
struct ExitRequest
{
    i32 code{};
    u8 signal{};
};

[[nodiscard]] constexpr u32 thread_index(usize process_slot, usize thread_slot)
{
    return static_cast<u32>(process_slot * max_threads_per_process + thread_slot);
}

// One process slot. `pid` (0 when free) and `lifecycle` are stored under the
// slot's task lock (allocation also holds the task table) and loaded by
// anyone; `pins` is read and written only under the task lock. Per-thread
// words other CPUs may read without the PCB live here as well.
// The task locks are spin locks on every profile, not FineLock: process slots
// sit in the exported scheduler layout, and the Kernel SDK does not carry
// OK_ARCH_SMP_START, so a FineLock (RankedSpinLock on SMP kernels, the smaller
// UpLock in an OS build) would give the kernel and its OS consumer different
// layouts. On a UP profile the lock is never contended.
using TaskLock = smp::RankedSpinLock<smp::LockRank::task>;
using TaskTableLock = smp::RankedSpinLock<smp::LockRank::task_table>;

template <typename Pcb, bool External = false>
struct BasicProcessSlot
{
    TaskLock task{};
    std::atomic<u32> pid{0};
    std::atomic<u32> lifecycle{static_cast<u32>(ProcessLifecycle::free)};
    // sched_setaffinity's per-thread masks (docs/modules/sysfs.md), by TCB
    // slot; the effective mask is the process mask & this one.
    std::array<std::atomic<u32>, max_threads_per_process> thread_affinity{};
    // Placement mirrors of the TCB fields of the same names, by TCB slot:
    // the CPU running the thread and the run queue holding its one entry.
    // Stored under the task lock together with the TCB field; stealing and
    // the idle check load them without it (spec 3.4).
    std::array<std::atomic<u32>, max_threads_per_process> on_cpu{};
    std::array<std::atomic<u32>, max_threads_per_process> queued_cpu{};

    constexpr BasicProcessSlot()
    {
        for (usize i = 0; i < max_threads_per_process; ++i)
        {
            std::construct_at(&on_cpu[i], no_cpu_word);
            std::construct_at(&queued_cpu[i], no_cpu_word);
        }
    }

    // RunFlag bits and the process affinity mask, mirrored under the task lock.
    std::atomic<u32> run_flags{0};
    std::atomic<u32> affinity{0xffff};
    u32 pins{};
    // Bound before publication. A reaped slot stays indexed through its last pin.
    TaskDirectory* directory{};
    u16 number{};
    // Under the task lock: the group transition in progress and the thread
    // that claimed it, and the status of a pending exit (RunFlag::pending_exit).
    GroupTransition transition{GroupTransition::none};
    u32 transition_tid{};
    ExitRequest exit_request{};
    std::conditional_t<External, Pcb*, Pcb> pcb{};
    void* storage{};
    void (*retire)(void*, u16, Pcb*){};

    Pcb& block()
    {
        if constexpr (External)
        {
            return *pcb;
        }
        else
        {
            return pcb;
        }
    }

    const Pcb& block() const
    {
        if constexpr (External)
        {
            return *pcb;
        }
        else
        {
            return pcb;
        }
    }

    void reclaim()
    {
        if constexpr (External)
        {
            if (pcb)
            {
                retire(storage, number, pcb);
                pcb = nullptr;
            }
        }
    }

    [[nodiscard]] ProcessLifecycle state() const
    {
        return static_cast<ProcessLifecycle>(lifecycle.load(std::memory_order_acquire));
    }

    [[nodiscard]] bool visible() const
    {
        return lifecycle_visible(state());
    }

    [[nodiscard]] bool flagged(RunFlag flag) const
    {
        return (run_flags.load(std::memory_order_acquire) & static_cast<u32>(flag)) != 0;
    }

    // Caller holds the task lock: a load and a store, never a read-modify-write.
    void set_flag(RunFlag flag, bool set)
    {
        const auto flags = run_flags.load(std::memory_order_relaxed);
        run_flags.store(
            set ? flags | static_cast<u32>(flag) : flags & ~static_cast<u32>(flag),
            std::memory_order_release
        );
        if (set)
        {
            // A racing pick takes this lock and sees the flag itself.
            for (const auto& owner : on_cpu)
            {
                if (const auto cpu = owner.load(std::memory_order_relaxed); cpu < smp::max_cpus)
                {
                    smp::return_work[cpu].post();
                }
            }
        }
    }

    // Whether the slot names `id` and is visible; a lock-free first test that
    // a pin repeats under the task lock. The pid is loaded again after the
    // lifecycle: a free and a reallocation between the two first loads would
    // otherwise pair the old pid with the new process's `live` (the new pid
    // is stored before its `live`, and ids are never reused).
    [[nodiscard]] bool names(u64 id) const
    {
        return id != 0 && pid.load(std::memory_order_acquire) == id && visible()
               && pid.load(std::memory_order_acquire) == id;
    }
};

// Holds a slot's task lock for a scope (the run queue Guard shape).
template <typename Slot>
class TaskGuard final
{
public:
    explicit TaskGuard(Slot& slot)
        : slot_(slot)
    {
        slot_.task.lock();
    }

    ~TaskGuard()
    {
        slot_.task.unlock();
    }

    TaskGuard(const TaskGuard&) = delete;
    TaskGuard& operator=(const TaskGuard&) = delete;

private:
    Slot& slot_;
};

// Keeps a process slot from being freed (spec 3.2): while a pin is held the
// slot keeps its pid and its PCB, even after the process was reaped. Taken
// while holding no lock at or above `task`. The last unpin of a reaped slot
// frees it.
template <typename Slot>
class BasicProcessPin final
{
public:
    BasicProcessPin() = default;

    // Pins the slot when it still names `id` and is in [live, zombie].
    [[nodiscard]] static BasicProcessPin acquire(Slot& slot, u64 id)
    {
        if (!slot.names(id))
        {
            return {};
        }
        TaskGuard guard{slot};
        if (!slot.names(id) || slot.pins == ~u32{0})
        {
            return {};
        }
        ++slot.pins;
        return BasicProcessPin{slot};
    }

    BasicProcessPin(BasicProcessPin&& other) noexcept
        : slot_(other.slot_)
    {
        other.slot_ = nullptr;
    }

    BasicProcessPin& operator=(BasicProcessPin&& other) noexcept
    {
        if (this != &other)
        {
            release();
            slot_ = other.slot_;
            other.slot_ = nullptr;
        }
        return *this;
    }

    BasicProcessPin(const BasicProcessPin&) = delete;
    BasicProcessPin& operator=(const BasicProcessPin&) = delete;

    ~BasicProcessPin()
    {
        release();
    }

    [[nodiscard]] explicit operator bool() const
    {
        return slot_ != nullptr;
    }

    [[nodiscard]] Slot* slot() const
    {
        return slot_;
    }

    [[nodiscard]] auto* get() const
    {
        return slot_ ? &slot_->block() : nullptr;
    }

    [[nodiscard]] auto* operator->() const
    {
        return get();
    }

    void release()
    {
        if (!slot_)
        {
            return;
        }
        unpin(*slot_);
        slot_ = nullptr;
    }

    // Drops one pin; the last pin of a reaped slot frees it.
    static void unpin(Slot& slot)
    {
        TaskGuard guard{slot};
        if (slot.pins == 0)
        {
            smp::count_check(smp::KernelCheck::pin, "ProcessPin underflow");
            return;
        }
        if (--slot.pins == 0 && slot.state() == ProcessLifecycle::reaped)
        {
            free_locked(slot);
        }
    }

    // Caller holds the slot's task lock and no pin remains.
    static void free_locked(Slot& slot)
    {
        slot.reclaim();
        slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::free), std::memory_order_release);
        slot.pid.store(0, std::memory_order_release);
        if (slot.directory)
        {
            slot.directory->release(slot.number);
        }
    }

private:
    explicit BasicProcessPin(Slot& slot)
        : slot_(&slot)
    {
    }

    Slot* slot_{};
};

// Slot allocation and release (spec 3.2), shared by the scheduler and the
// task-table models. Each one runs with the task table held.

// Claims the first free slot from `next` on as an embryo (next-fit) and
// advances `next` past it. A free slot holds no pin: one that does is a pin
// accounting fault, counted and skipped, never handed out.
template <typename Slot>
[[nodiscard]] Slot* claim_free_slot(Slot* slots, usize count, usize& next)
{
    for (usize offset = 0; offset < count; ++offset)
    {
        const usize index = (next + offset) % count;
        auto& slot = slots[index];
        if (slot.state() != ProcessLifecycle::free)
        {
            continue;
        }
        TaskGuard guard{slot};
        if (slot.state() != ProcessLifecycle::free)
        {
            continue;
        }
        if (slot.pins != 0)
        {
            smp::count_check(smp::KernelCheck::pin, "free process slot still pinned");
            continue;
        }
        next = (index + 1) % count;
        slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::embryo), std::memory_order_release);
        return &slot;
    }
    return nullptr;
}

// Publishes an embryo whose PCB is complete under `id`: lookups and pins see
// the slot from here on. An embryo is invisible, so it cannot have gained a
// pin; a pin found here is counted, and kept rather than overwritten.
template <typename Slot>
void publish_slot(Slot& slot, u64 id)
{
    TaskGuard guard{slot};
    if (slot.pins != 0 || slot.state() != ProcessLifecycle::embryo)
    {
        smp::count_check(smp::KernelCheck::pin, "published process slot not an unpinned embryo");
    }
    if (slot.directory)
    {
        slot.directory->install(thread_index(slot.number, 0), static_cast<u32>(id));
    }
    slot.pid.store(static_cast<u32>(id), std::memory_order_release);
    slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::live), std::memory_order_release);
}

// Reaped: the slot is freed now when nothing pins it, else by the last unpin.
// A pinned slot keeps its pid and PCB meanwhile.
template <typename Slot>
void release_slot(Slot& slot)
{
    TaskGuard guard{slot};
    slot.lifecycle.store(static_cast<u32>(ProcessLifecycle::reaped), std::memory_order_release);
    if (slot.pins == 0)
    {
        BasicProcessPin<Slot>::free_locked(slot);
    }
}

// The [live, zombie] processes of a slot table, in slot order. Iteration loads
// each slot's lifecycle; callers hold the kernel lock (later the task table).
template <typename Slot, typename Pcb>
class BasicProcessRange final
{
public:
    constexpr BasicProcessRange(Slot* slots, usize count)
        : BasicProcessRange(slots, count, ProcessIndices{count})
    {
    }

    constexpr BasicProcessRange(Slot* slots, usize count, ProcessIndices indices)
        : slots_(slots)
        , count_(count)
        , indices_(indices)
    {
    }

    // A mutable range reads as a const one.
    template <typename OtherSlot, typename OtherPcb>
    requires(!std::same_as<OtherSlot, Slot> && std::convertible_to<OtherSlot*, Slot*>)
    constexpr BasicProcessRange(const BasicProcessRange<OtherSlot, OtherPcb>& other)
        : slots_(other.slot_data())
        , count_(other.slot_count())
        , indices_(other.indices())
    {
    }

    [[nodiscard]] Slot* slot_data() const
    {
        return slots_;
    }

    [[nodiscard]] usize slot_count() const
    {
        return count_;
    }

    [[nodiscard]] constexpr ProcessIndices indices() const
    {
        return indices_;
    }

    class Iterator
    {
    public:
        using value_type = Pcb;
        using difference_type = std::ptrdiff_t;
        Iterator() = default;

        Iterator(Slot* slot, ProcessIndices indices)
            : slot_(slot)
            , remaining_(indices)
        {
            skip();
        }

        Pcb& operator*() const
        {
            return slot_[*remaining_].block();
        }

        Pcb* operator->() const
        {
            return &slot_[*remaining_].block();
        }

        Iterator& operator++()
        {
            ++remaining_;
            skip();
            return *this;
        }

        Iterator operator++(int)
        {
            auto previous = *this;
            ++*this;
            return previous;
        }

        bool operator==(const Iterator& other) const
        {
            return slot_ == other.slot_ && remaining_ == other.remaining_;
        }

    private:
        void skip()
        {
            while (remaining_ != remaining_.end() && !slot_[*remaining_].visible())
            {
                ++remaining_;
            }
        }

        Slot* slot_{};
        ProcessIndices remaining_{};
    };

    [[nodiscard]] Iterator begin() const
    {
        return {slots_, indices_};
    }

    [[nodiscard]] Iterator end() const
    {
        return {slots_, ProcessIndices{}};
    }

    // Slot positions for policies that resume after a given process.
    [[nodiscard]] static constexpr usize capacity()
    {
        return max_processes;
    }

    [[nodiscard]] Pcb* at(usize slot) const
    {
        return slot < count_ && slots_[slot].visible() ? &slots_[slot].block() : nullptr;
    }

    [[nodiscard]] usize size() const
    {
        usize visible = 0;
        for (auto i : indices_)
        {
            visible += slots_[i].visible();
        }
        return visible;
    }

    [[nodiscard]] bool empty() const
    {
        return size() == 0;
    }

private:
    Slot* slots_;
    usize count_;
    ProcessIndices indices_;
};

// A range over a fixed TCB array, or a process's banks of them, that yields the slots whose state passes
// `Filter` (live threads, or every record), in slot order.
template <typename Tcb>
using ThreadControlBank = std::remove_const_t<Tcb>* const*;

template <typename Tcb, typename Filter>
class ThreadSlotRange final
{
public:
    ThreadSlotRange(Tcb* slots, usize count)
        : slots_(slots)
    {
        for (usize i = 0; i < count; ++i)
        {
            if (Filter{}(slots[i].slot_state))
            {
                bits_ |= u32{1} << i;
            }
        }
    }

    // `banks` holds the banks after the first; the mask names backed slots only.
    ThreadSlotRange(Tcb* slots, ThreadControlBank<Tcb> banks, u32 mask, usize count)
        : slots_(slots)
        , banks_(banks)
        , bits_(mask)
        , count_(count)
    {
    }

    class Iterator
    {
    public:
        using value_type = Tcb;
        using difference_type = std::ptrdiff_t;
        Iterator() = default;

        Iterator(Tcb* slots, ThreadControlBank<Tcb> banks, u32 bits)
            : slots_(slots)
            , banks_(banks)
            , remaining_(bits)
        {
            skip();
        }

        Tcb& operator*() const
        {
            const auto slot = *remaining_;
            return banks_ && slot >= thread_bank_slots ? banks_[slot / thread_bank_slots - 1][slot % thread_bank_slots]
                                                       : slots_[slot];
        }

        Tcb* operator->() const
        {
            return &**this;
        }

        Iterator& operator++()
        {
            ++remaining_;
            skip();
            return *this;
        }

        Iterator operator++(int)
        {
            auto old = *this;
            ++*this;
            return old;
        }

        bool operator==(const Iterator&) const = default;

    private:
        void skip()
        {
            while (remaining_ != remaining_.end() && !Filter{}((**this).slot_state))
            {
                ++remaining_;
            }
        }

        Tcb* slots_{};
        ThreadControlBank<Tcb> banks_{};
        SlotIndices remaining_{};
    };

    Iterator begin() const
    {
        return {slots_, banks_, bits_};
    }

    Iterator end() const
    {
        return {slots_, banks_, 0};
    }

    usize size() const
    {
        if (count_)
        {
            return *count_;
        }
        usize n = 0;
        for ([[maybe_unused]] auto& t : *this)
        {
            ++n;
        }
        return n;
    }

    bool empty() const
    {
        return begin() == end();
    }

private:
    Tcb* slots_;
    ThreadControlBank<Tcb> banks_{};
    u32 bits_{};
    std::optional<usize> count_{};
};

struct LiveThreadSlot
{
    [[nodiscard]] constexpr bool operator()(ThreadSlotState state) const
    {
        return state == ThreadSlotState::live;
    }
};

struct RecordedThreadSlot
{
    [[nodiscard]] constexpr bool operator()(ThreadSlotState state) const
    {
        return state == ThreadSlotState::live || state == ThreadSlotState::exited;
    }
};

// Accounting-clock time of one CPU (SchedulerState::set_accounting_clock):
// when the running thread was put on it (0: none), and all time threads spent
// on it, plus dispatch counts and the occupant. Only the owning CPU writes.
// The seqcount uses 32-bit words for profiles without 64-bit atomics.
class CpuTimes
{
    static constexpr usize word_count = 10;

public:
    struct Sample
    {
        u64 since_ns{};
        u64 busy_ns{};
        u64 dispatches{};
        u64 busy_dispatches{};
        ThreadRef current{};
    };

    void dispatch(bool busy, std::optional<u64> since = {}, ThreadRef current = {}) noexcept
    {
        auto sample = read();
        if (since)
        {
            sample.since_ns = *since;
            sample.current = current;
        }
        ++sample.dispatches;
        sample.busy_dispatches += busy;
        write(sample);
    }

    void write(Sample value) noexcept
    {
        publish([&] { return value; });
    }

    // Both ends of a slice take their clock sample inside the update.
    void publish(auto sample) noexcept
    {
        const auto start = __atomic_load_n(&sequence_, __ATOMIC_RELAXED);
        __atomic_store_n(&sequence_, start + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
        const Sample value = sample();
        const u32 words[word_count]{
            static_cast<u32>(value.since_ns),
            static_cast<u32>(value.since_ns >> 32),
            static_cast<u32>(value.busy_ns),
            static_cast<u32>(value.busy_ns >> 32),
            static_cast<u32>(value.dispatches),
            static_cast<u32>(value.dispatches >> 32),
            static_cast<u32>(value.busy_dispatches),
            static_cast<u32>(value.busy_dispatches >> 32),
            static_cast<u32>(value.current.pid),
            static_cast<u32>(value.current.tid)
        };
        for (usize i = 0; i < word_count; ++i)
        {
            __atomic_store_n(&words_[i], words[i], __ATOMIC_RELAXED);
        }
        __atomic_store_n(&sequence_, start + 2, __ATOMIC_RELEASE);
    }

    [[nodiscard]] auto observe(auto measure) const noexcept
    {
        for (;;)
        {
            const auto before = __atomic_load_n(&sequence_, __ATOMIC_ACQUIRE);
            if (before & 1)
            {
                arch::ArchOperations::spin_pause();
                continue;
            }
            u32 words[word_count];
            for (usize i = 0; i < word_count; ++i)
            {
                words[i] = __atomic_load_n(&words_[i], __ATOMIC_RELAXED);
            }
            const auto value = measure(
                Sample{
                    words[0] | u64{words[1]} << 32,
                    words[2] | u64{words[3]} << 32,
                    words[4] | u64{words[5]} << 32,
                    words[6] | u64{words[7]} << 32,
                    {words[8], words[9]}
                }
            );
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            if (__atomic_load_n(&sequence_, __ATOMIC_RELAXED) == before)
            {
                return value;
            }
            arch::ArchOperations::spin_pause();
        }
    }

    [[nodiscard]] Sample read() const noexcept
    {
        return observe([](Sample sample) { return sample; });
    }

private:
    u32 sequence_{};
    u32 words_[word_count]{};
};

// What a CPU runs, written only by that CPU (and by configure/teardown under
// the kernel lock). The PCB/TCB pointers are the CPU's caller binding (spec
// 3.5): valid while the thread occupies the CPU, because its slot is never
// freed while it does.
template <typename Pcb, typename Tcb>
struct alignas(64) BasicCpuSlot
{
    u64 pid{};
    u64 tid{};
    Pcb* process{};
    Tcb* thread{};
    CpuTimes times{};
    bool parked{};

    [[nodiscard]] bool occupied() const
    {
        return tid != 0;
    }
};

} // namespace ok::sched
