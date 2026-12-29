#pragma once

#include "ok/core/types.hpp"
#include "ok/sched/active_tree.hpp"
#include "ok/smp/smp.hpp"

#include <array>
#include <atomic>
#include <concepts>
#include <optional>

namespace ok::sched
{

using ProcessId = u64;
using ThreadId = u64;

// A thread named by its identities: the external form (syscalls, tests).
struct ThreadRef
{
    ProcessId pid{};
    ThreadId tid{};

    [[nodiscard]] constexpr bool operator==(const ThreadRef&) const = default;
};

inline constexpr u32 invalid_thread_index = ~u32{};

// A thread named by its fixed TCB slot (process slot * 8 + thread slot) and
// its id. Slots never move and tids are never reused (they stay below 2^30),
// so a handle names its thread exactly while that slot still holds that tid.
// Placement records carry handles, never PCB/TCB addresses.
struct ThreadHandle
{
    u32 index{invalid_thread_index};
    u32 tid{};
    // A run-queue entry's enqueue number (ThreadControlBlock::queue_sequence
    // when it was pushed); not part of the thread's identity.
    u16 sequence{};

    [[nodiscard]] constexpr bool valid() const
    {
        return index != invalid_thread_index && tid != 0;
    }

    [[nodiscard]] constexpr bool operator==(const ThreadHandle& other) const
    {
        return index == other.index && tid == other.tid;
    }
};

template <typename T>
concept RunQueueLock = requires(T& lock) {
    lock.lock();
    lock.unlock();
    { lock.try_lock() } -> std::same_as<bool>;
};

struct AnyThreadRef
{
    template <typename Entry>
    [[nodiscard]] constexpr bool operator()(Entry) const
    {
        return true;
    }
};

// Every operation takes only this queue's lock and releases it before
// returning, so a caller never holds two queue locks. `try_take_first` is the
// stealing edge: it never spins on a contended victim.
template <typename Q>
concept RunQueue = requires(Q& queue, const Q& view, typename Q::Entry ref, AnyThreadRef any) {
    requires requires { queue.push(ref); } || requires(typename Q::Node& node) { queue.push(node, ref); };
    { queue.pop() } -> std::same_as<std::optional<typename Q::Entry>>;
    requires requires { queue.remove(ref); } || requires(typename Q::Node& node) { queue.remove(node, ref); };
    { queue.try_take_first(any) } -> std::same_as<std::optional<typename Q::Entry>>;
    { view.contains(ref) } -> std::same_as<bool>;
    { view.size() } -> std::same_as<usize>;
};

// Each queue has a virtual clock that advances by the CPU time its threads
// use, divided among them. A thread's position is its lag from that clock: it
// grows by the time the thread runs and shrinks while it sleeps. A pop takes
// the thread furthest behind; threads within `fair_granule_ns` of it take
// turns in FIFO order.
//
// An entry's position is fixed while it waits and the clock passes it after a
// bounded amount of others' work, so no thread that spins or keeps waking can
// hold another back for good.
inline constexpr i64 fair_granule_ns = 2'000'000;
// A small fraction of the FIFO window for completed calls beside a peer.
inline constexpr u64 contested_turn_ns = 125'000;
// How far a thread that slept may be behind the clock: it runs soon, and its
// sleep is no store of CPU time.
inline constexpr i64 fair_credit_ns = 5'000'000;
// How far one long kernel operation (a journal commit on a slow disk) may put
// a thread ahead of the others.
inline constexpr i64 fair_debt_ns = 250'000'000;

[[nodiscard]] constexpr i64 bounded_lag(i64 lag)
{
    return lag < -fair_credit_ns ? -fair_credit_ns : lag > fair_debt_ns ? fair_debt_ns : lag;
}

// Charge 25 percent more virtual time per nice step. Bound the product
// before scaling, independently of the actual CPU accounting.
[[nodiscard]] constexpr u64 nice_runtime(u64 ran, i8 nice)
{
    if (!nice)
    {
        return ran;
    }
    static constexpr auto factors = []
    {
        std::array<u32, 40> values{};
        values[20] = 65536;
        for (usize i = 21; i < 40; ++i)
        {
            values[i] = values[i - 1] * 5 / 4;
        }
        for (usize i = 20; i > 0; --i)
        {
            values[i - 1] = values[i] * 4 / 5;
        }
        return values;
    }();
    if (ran > 100000000000ULL)
    {
        return 2 * fair_debt_ns;
    }
    return (ran * factors[20 + nice]) >> 16;
}

enum class SharingPolicy : u8
{
    normal,
    batch = 3,
    idle = 5
};

[[nodiscard]] constexpr u64 charged_runtime(u64 ran, i8 nice, SharingPolicy policy)
{
    // Idle work has a fixed weight below the lowest nice weight.
    return policy == SharingPolicy::idle ? nice_runtime(ran, 19) * 5 : nice_runtime(ran, nice);
}

// The lag after `ns` more on the CPU, or after a sleep of `ns`.
[[nodiscard]] constexpr i64 lag_after_run(i64 lag, u64 ns)
{
    return ns >= static_cast<u64>(2 * fair_debt_ns) ? fair_debt_ns : bounded_lag(lag + static_cast<i64>(ns));
}

[[nodiscard]] constexpr i64 lag_after_sleep(i64 lag, u64 ns)
{
    return ns >= static_cast<u64>(2 * fair_debt_ns) ? -fair_credit_ns : bounded_lag(lag - static_cast<i64>(ns));
}

// Bounded queue of thread names (identities or handles) owned by one CPU,
// popped in the order above; entries pushed without a lag are plain FIFO. A
// closed queue (its CPU is offline) refuses pushes; `size()` is an atomic
// mirror of the entry count that idle checks and victim choice load without
// the lock.
template <usize Capacity, RunQueueLock Lock = smp::SpinLock, typename EntryType = ThreadRef>
class CpuRunQueue final
{
    static_assert(Capacity != 0);

public:
    using Entry = EntryType;
    constexpr CpuRunQueue() = default;
    CpuRunQueue(const CpuRunQueue&) = delete;
    CpuRunQueue& operator=(const CpuRunQueue&) = delete;

    [[nodiscard]] static constexpr usize capacity()
    {
        return Capacity;
    }

    Status push(Entry ref, i64 lag = 0)
    {
        Guard guard{lock_};
        if (closed_.load(std::memory_order_relaxed))
        {
            return Status::denied("CPU run queue is closed");
        }
        const auto count = count_.load(std::memory_order_relaxed);
        if (count == Capacity)
        {
            return Status::overflow("CPU run queue is full");
        }
        entries_[slot(count)] = ref;
        positions_[slot(count)] = clock_ + bounded_lag(lag);
        count_.store(count + 1, std::memory_order_relaxed);
        return {};
    }

    std::optional<Entry> pop()
    {
        return pop(nullptr);
    }

    // `lag`: receives the entry's lag. `served`: all CPU time this queue's CPU
    // has given to threads (monotonic); the clock advances by what is new.
    std::optional<Entry> pop(i64* lag, u64 served = 0)
    {
        Guard guard{lock_};
        const auto count = count_.load(std::memory_order_relaxed);
        if (served > served_)
        {
            const u64 ran = served - served_;
            served_ = served;
            const auto share = static_cast<u32>(ran < static_cast<u64>(fair_debt_ns) ? ran : fair_debt_ns);
            clock_ += share / static_cast<u32>(count + 1);
        }
        const auto index = next([](Entry) { return true; });
        if (index == Capacity)
        {
            return std::nullopt;
        }
        // An idle queue's clock follows the thread it runs next.
        if (positions_[slot(index)] > clock_)
        {
            clock_ = positions_[slot(index)];
        }
        return take(index, lag);
    }

    // O(n); the remaining entries keep their FIFO order.
    bool remove(Entry ref)
    {
        Guard guard{lock_};
        const auto index = find(ref);
        if (index == Capacity)
        {
            return false;
        }
        static_cast<void>(take(index));
        return true;
    }

    // Removes the entry a pop would take among those `eligible` accepts; it
    // runs under this queue's lock. Returns nothing when the lock is contended.
    template <typename Predicate>
    requires std::predicate<Predicate&, Entry>
    std::optional<Entry> try_take_first(Predicate&& eligible, i64* lag = nullptr)
    {
        if (!lock_.try_lock())
        {
            return std::nullopt;
        }
        std::optional<Entry> taken{};
        if (const auto index = next(eligible); index != Capacity)
        {
            taken = take(index, lag);
        }
        lock_.unlock();
        return taken;
    }

    // Inspect work without consuming a wakeup probe or changing the queue clock.
    template <typename Predicate>
    requires std::predicate<Predicate&, Entry>
    [[nodiscard]] bool any(Predicate eligible) const
    {
        Guard guard{lock_};
        return next(eligible) != Capacity;
    }

    [[nodiscard]] bool contains(Entry ref) const
    {
        Guard guard{lock_};
        return find(ref) != Capacity;
    }

    // A snapshot; exact only while the owner serializes queue mutation.
    [[nodiscard]] usize size() const
    {
        return count_.load(std::memory_order_relaxed);
    }

    [[nodiscard]] bool empty() const
    {
        return size() == 0;
    }

    // Closing does not drain: the caller pops the remaining entries and
    // places them again. A push that raced the close was refused.
    void set_closed(bool closed)
    {
        Guard guard{lock_};
        closed_.store(closed, std::memory_order_relaxed);
    }

    [[nodiscard]] bool closed() const
    {
        return closed_.load(std::memory_order_relaxed);
    }

private:
    class Guard final
    {
    public:
        explicit Guard(Lock& lock)
            : lock_(lock)
        {
            lock_.lock();
        }

        ~Guard()
        {
            lock_.unlock();
        }

        Guard(const Guard&) = delete;
        Guard& operator=(const Guard&) = delete;

    private:
        Lock& lock_;
    };

    [[nodiscard]] usize slot(usize index) const
    {
        return (head_ + index) % Capacity;
    }

    [[nodiscard]] usize find(Entry ref) const
    {
        const auto count = count_.load(std::memory_order_relaxed);
        for (usize index = 0; index < count; ++index)
        {
            if (entries_[slot(index)] == ref)
            {
                return index;
            }
        }
        return Capacity;
    }

    // The oldest eligible entry within the granule of the one furthest behind.
    // Caller holds the lock.
    template <typename Predicate>
    [[nodiscard]] usize next(Predicate&& eligible) const
    {
        const auto count = count_.load(std::memory_order_relaxed);
        usize best = Capacity;
        for (usize index = 0; index < count; ++index)
        {
            if ((best == Capacity || positions_[slot(index)] < positions_[slot(best)])
                && eligible(entries_[slot(index)]))
            {
                best = index;
            }
        }
        if (best == Capacity)
        {
            return Capacity;
        }
        const i64 limit = positions_[slot(best)] + fair_granule_ns;
        for (usize index = 0; index < best; ++index)
        {
            if (positions_[slot(index)] <= limit && eligible(entries_[slot(index)]))
            {
                return index;
            }
        }
        return best;
    }

    // Caller holds the lock and passes an occupied index.
    Entry take(usize index, i64* lag = nullptr)
    {
        const auto count = count_.load(std::memory_order_relaxed);
        const auto taken = entries_[slot(index)];
        if (lag)
        {
            *lag = positions_[slot(index)] - clock_;
        }
        if (index == 0)
        {
            entries_[head_] = {};
            head_ = slot(1);
        }
        else
        {
            for (auto later = index + 1; later < count; ++later)
            {
                entries_[slot(later - 1)] = entries_[slot(later)];
                positions_[slot(later - 1)] = positions_[slot(later)];
            }
            entries_[slot(count - 1)] = {};
        }
        count_.store(count - 1, std::memory_order_relaxed);
        return taken;
    }

    mutable Lock lock_{};
    usize head_{};
    std::atomic<usize> count_{0};
    std::atomic<bool> closed_{false};
    std::array<Entry, Capacity> entries_{};
    // Virtual clock and each entry's position on it, in nanoseconds.
    i64 clock_{};
    u64 served_{};
    std::array<i64, Capacity> positions_{};
};

using RunTree = ActiveTree<ThreadHandle, i64>;

template <usize Capacity, RunQueueLock Lock>
class ActiveRunQueue
{
public:
    using Node = RunTree::Node;
    using Entry = ThreadHandle;

    static constexpr usize capacity()
    {
        return Capacity;
    }

    // `preferred`: a later pop that names the entry's thread takes it first
    // among the entries within the fair granule.
    Status push(
        Node& node,
        Entry ref,
        i64 lag = 0,
        bool preferred = false,
        bool handoff = false,
        u64 (*now)() noexcept = nullptr
    )
    {
        const typename Lock::Guard guard(lock_);
        if (closed_.load(std::memory_order_relaxed))
        {
            return Status::denied("CPU run queue is closed");
        }
        if (node.height || tree_.size() == Capacity)
        {
            return Status::overflow("duplicate or full run queue");
        }
        if (!tree_.root())
        {
            waiting_since_ = now ? now() : 0;
        }
        tree_.set(node, ref, clock_ + bounded_lag(lag));
        if (preferred)
        {
            preferred_ = &node;
        }
        if (handoff && !handoff_)
        {
            handoff_ = &node;
        }
        count_.store(tree_.size(), std::memory_order_relaxed);
        return {};
    }

    // A first arrival can interrupt a very long unopposed run. Exclude
    // that prefix from both the runner's lag and the next pop's clock.
    u64 contended_runtime(u64 end, u64 ran, u64 served)
    {
        const typename Lock::Guard guard(lock_);
        const auto waiting = tree_.root() && end > waiting_since_ ? end - waiting_since_ : 0;
        const auto shared = waiting < ran ? waiting : ran;
        served_ = served - shared;
        return shared;
    }

    bool remove(Node& node, Entry ref)
    {
        const typename Lock::Guard guard(lock_);
        if (node.value != ref || !tree_.remove(node))
        {
            return false;
        }
        forget(node);
        count_.store(tree_.size(), std::memory_order_relaxed);
        return true;
    }

    std::optional<Entry> pop(i64* lag = nullptr, u64 served = 0, u32 preferred_tid = 0, bool parked = false)
    {
        const typename Lock::Guard guard(lock_);
        if (served > served_)
        {
            auto ran = served - served_;
            served_ = served;
            clock_ += static_cast<u32>(ran < static_cast<u64>(fair_debt_ns) ? ran : fair_debt_ns)
                      / static_cast<u32>(tree_.size() + 1);
        }
        if (!tree_.root())
        {
            return {};
        }
        const auto limit = tree_.root()->minimum + fair_granule_ns;
        auto* peer = handoff_;
        handoff_ = nullptr;
        Node* node{};
        if (preferred_tid && preferred_ && preferred_->value.tid == preferred_tid && preferred_->key <= limit)
        {
            node = preferred_;
        }
        // Only the very next pick may take the peer. Bound FIFO bypass even on a stalled clock.
        else if (parked && peer && !bypassed_ && peer->key <= limit)
        {
            node = peer;
        }
        bypassed_ = node && node == peer && tree_.size() > 1;
        if (!node)
        {
            node = tree_.first(limit);
        }
        if (node->key > clock_)
        {
            clock_ = node->key;
        }
        return take(node, lag);
    }

    template <class Eligible>
    std::optional<Entry> try_take_first(Eligible eligible, i64* lag = nullptr)
    {
        if (!lock_.try_lock())
        {
            return {};
        }
        Node* chosen = nullptr;
        if (auto* root = tree_.root())
        {
            auto* first = tree_.first(root->minimum + fair_granule_ns);
            if (eligible(first->value) && first == RunTree::leftmost(root))
            {
                chosen = first;
            }
            else
            {
                // Affinity can exclude the global minimum.
                Node* best = nullptr;
                for (auto* n = RunTree::leftmost(root); n; n = RunTree::next(n))
                {
                    if ((!best || n->key < best->key) && eligible(n->value))
                    {
                        best = n;
                    }
                }
                if (best)
                {
                    for (auto* n = RunTree::leftmost(root); n; n = RunTree::next(n))
                    {
                        if (n->key <= best->key + fair_granule_ns && eligible(n->value))
                        {
                            chosen = n;
                            break;
                        }
                    }
                }
            }
        }
        std::optional<Entry> result;
        if (chosen)
        {
            result = take(chosen, lag);
        }
        lock_.unlock();
        return result;
    }

    bool any(auto eligible) const
    {
        const typename Lock::Guard guard(lock_);
        for (auto* n = RunTree::leftmost(tree_.root()); n; n = RunTree::next(n))
        {
            if (eligible(n->value))
            {
                return true;
            }
        }
        return false;
    }

    bool contains(Entry ref) const
    {
        return any([&](Entry other) { return ref == other; });
    }

    // Only compare positions on this queue's clock. A steal carries its lag.
    bool preempts(i64 running_lag) const
    {
        const typename Lock::Guard guard(lock_);
        const auto* root = tree_.root();
        return root && root->minimum - clock_ + static_cast<i64>(contested_turn_ns) <= running_lag;
    }

    usize size() const
    {
        return count_.load(std::memory_order_relaxed);
    }

    bool empty() const
    {
        return !size();
    }

    void set_closed(bool closed)
    {
        const typename Lock::Guard guard(lock_);
        closed_.store(closed, std::memory_order_relaxed);
    }

    bool closed() const
    {
        return closed_.load(std::memory_order_relaxed);
    }

private:
    void forget(const Node& node)
    {
        if (handoff_ == &node)
        {
            handoff_ = nullptr;
        }
        if (preferred_ == &node)
        {
            preferred_ = nullptr;
        }
    }

    Entry take(Node* n, i64* lag)
    {
        auto value = n->value;
        if (lag)
        {
            *lag = n->key - clock_;
        }
        tree_.remove(*n);
        forget(*n);
        count_.store(tree_.size(), std::memory_order_relaxed);
        return value;
    }

    RunTree tree_{};
    Node* preferred_{};
    Node* handoff_{};
    mutable Lock lock_{};
    std::atomic<usize> count_{};
    std::atomic<bool> closed_{};
    bool bypassed_{};
    i64 clock_{};
    u64 waiting_since_{};
    u64 served_{};
};

} // namespace ok::sched
