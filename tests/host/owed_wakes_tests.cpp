// Hosted model of the owed-wake protocol (ok/sched/owed_wakes.hpp) that makes
// the poll audit exact (spec 4.10). Host threads stand in for CPUs through
// ScopedHostedCpu; no syscall, poll object or guest runs.
//
// The race: a producer commits a channel's condition under the condition's
// lock and wakes the channel after releasing it (spec 4.3 A2). An auditor
// that reads the condition under the same lock can see readiness while the
// waiter is still pending: either the producer's wake is on its way (benign)
// or it was lost. While a wake is owed the audit defers its verdict (the
// wait stays pending); with none owed it completes the wait and counts the
// readiness when its own completion is the one that ends the wait.
//
// Checked here:
//   - owe/settle, the 27-bit key, the overflow word and the batch;
//   - benign: with every producer owing its wake, a racing auditor never
//     counts, although it does catch the window (readiness, wait pending);
//   - control: the same producers without the mark, so the auditor counts
//     the benign window: the mark is what tells it apart;
//   - lost: a producer that commits and never wakes is counted every time,
//     also when it owed the wake during an earlier audit (deferred, then
//     counted once the mark settled with no wake).
#include "ok/sched/owed_wakes.hpp"
#include "ok/smp/cpu.hpp"
#include "ok/smp/lock.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

using namespace ok;

namespace
{

int checks = 0;

void expect(bool condition, const char* what)
{
    ++checks;
    if (!condition)
    {
        std::fprintf(stderr, "FAIL %s\n", what);
        std::exit(1);
    }
}

constexpr u8 pipe_read = 2;
constexpr u64 channel = 5;

// One channel: the condition (bytes buffered) under its lock, and a waiter
// whose wait is pending until a completion (by the producer's wake or the
// auditor's repair) exchanges it.
struct Channel
{
    smp::RankedSpinLock<smp::LockRank::pipe> lock{};
    u32 buffered{};                  // Under the lock.
    std::atomic<bool> pending{true}; // The waiter's wait.

    bool complete()
    {
        return pending.exchange(false, std::memory_order_acq_rel);
    }
};

struct Verdicts
{
    u64 windows{}; // Readiness seen with the wait still pending.
    u64 owed{};    // Of those, a wake was owed: the verdict was deferred.
    u64 counted{}; // Readiness without a wake: the audit's poll_audit_ready.
};

// The audit's order (src/user/runtime/wait.cpp audit_probed_poll): read the
// condition under its lock, then the owed marks; defer while a wake is owed,
// else complete.
template <bool UseMarks>
void audit(Channel& c, const sched::OwedWakes& owed, Verdicts& v)
{
    bool ready;
    {
        c.lock.lock();
        ready = c.buffered != 0;
        c.lock.unlock();
    }
    if (!ready)
    {
        return;
    }
    sched::OwedWakes::reader_fence();
    const bool window = c.pending.load(std::memory_order_acquire);
    const bool is_owed = UseMarks && owed.owed(pipe_read, channel);
    if (window)
    {
        ++v.windows;
    }
    if (is_owed)
    {
        if (window)
        {
            ++v.owed;
        }
        return;
    }
    if (c.complete())
    {
        ++v.counted;
    }
}

// One producer round: commit under the lock, wake after it (A2). With
// `wake` false the wake is lost (a missing wake site).
template <bool Owe>
void produce(Channel& c, sched::OwedWakes& owed, bool wake)
{
    sched::OwedWakeBatch batch{owed};
    {
        c.lock.lock();
        ++c.buffered;
        if constexpr (Owe)
        {
            batch.owe(pipe_read, channel);
        }
        c.lock.unlock();
    }
    // A stretch between the unlock and the wake, so that the window is wide
    // enough for the auditor to land in it now and then.
    for (int spin = 0; spin < 4096; ++spin)
    {
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    if (wake)
    {
        c.complete();
    }
}

// Producer on CPU 1, auditor on CPU 2, `rounds` times: the waiter re-arms
// (consumes and goes pending again) between rounds.
template <bool Owe, bool UseMarks>
Verdicts race(usize rounds)
{
    sched::OwedWakes owed{};
    Channel c{};
    Verdicts v{};
    std::atomic<usize> round{0}, auditing{0}, produced{0}, audited{0};
    std::thread producer(
        [&]
        {
            const smp::ScopedHostedCpu cpu(1);
            for (usize r = 1; r <= rounds; ++r)
            {
                // The auditor is already polling when the producer commits.
                while (auditing.load(std::memory_order_acquire) != r)
                {
                    std::this_thread::yield();
                }
                produce<Owe>(c, owed, true);
                produced.store(r, std::memory_order_release);
            }
        }
    );
    std::thread auditor(
        [&]
        {
            const smp::ScopedHostedCpu cpu(2);
            for (usize r = 1; r <= rounds; ++r)
            {
                while (round.load(std::memory_order_acquire) != r)
                {
                    std::this_thread::yield();
                }
                auditing.store(r, std::memory_order_release);
                // Audit until the round's wake is done and its mark settled.
                while (produced.load(std::memory_order_acquire) != r)
                {
                    audit<UseMarks>(c, owed, v);
                }
                audited.store(r, std::memory_order_release);
            }
        }
    );
    for (usize r = 1; r <= rounds; ++r)
    {
        // The waiter (CPU 0): consumes what is buffered and waits again.
        c.lock.lock();
        c.buffered = 0;
        c.lock.unlock();
        c.pending.store(true, std::memory_order_release);
        round.store(r, std::memory_order_release);
        while (audited.load(std::memory_order_acquire) != r)
        {
            std::this_thread::yield();
        }
    }
    producer.join();
    auditor.join();
    expect(owed.outstanding() == 0, "a mark outlived its producer");
    return v;
}

void unit()
{
    sched::OwedWakes owed{};
    const smp::ScopedHostedCpu cpu(3);
    expect(!owed.owed(pipe_read, channel) && owed.outstanding() == 0, "an empty table owes nothing");
    {
        sched::OwedWakeBatch batch{owed};
        batch.owe(pipe_read, channel);
        batch.owe(3, channel); // pipe_write on the same key
        expect(owed.owed(pipe_read, channel) && owed.owed(3, channel), "owed channels not visible");
        expect(!owed.owed(pipe_read, channel + 1) && !owed.owed(13, channel), "another channel reads as owed");
        // Keys compare on their low 27 bits.
        expect(owed.owed(pipe_read, channel | (u64{1} << 40)), "the key's low bits are its identity");
        expect(owed.outstanding() == 2, "two marks outstanding");
    }
    expect(owed.outstanding() == 0 && !owed.owed(pipe_read, channel), "the batch did not settle");
    {
        // Past the batch's capacity every channel reads as owed (overflow).
        sched::OwedWakeBatch batch{owed};
        for (u64 key = 0; key < sched::OwedWakeBatch::capacity + 1; ++key)
        {
            batch.owe(pipe_read, 100 + key);
        }
        expect(owed.owed(13, 999), "an overflowing batch must make every channel owed");
    }
    expect(owed.outstanding() == 0 && !owed.owed(13, 999), "the overflow did not settle");
    {
        // Past the CPU's slots too.
        std::array<sched::OwedWakes::Mark, sched::OwedWakes::slots_per_cpu + 1> marks{};
        for (usize i = 0; i < marks.size(); ++i)
        {
            marks[i] = owed.owe(pipe_read, 200 + i);
        }
        expect(marks.back().slot == sched::OwedWakes::overflow_slot && owed.owed(13, 999), "slot overflow");
        for (const auto mark : marks)
        {
            owed.settle(mark);
        }
    }
    expect(owed.outstanding() == 0, "slot overflow did not settle");
}

void lost()
{
    // A producer that commits and never wakes: counted on every round.
    sched::OwedWakes owed{};
    Channel c{};
    Verdicts v{};
    const smp::ScopedHostedCpu cpu(1);
    for (int r = 0; r < 100; ++r)
    {
        c.buffered = 0;
        c.pending.store(true);
        produce<true>(c, owed, false);
        audit<true>(c, owed, v);
    }
    expect(v.counted == 100 && v.owed == 0, "a lost wake was not counted every time");
    // Owed during one audit, then settled with no wake: deferred, then counted.
    v = {};
    c.buffered = 0;
    c.pending.store(true);
    {
        sched::OwedWakeBatch batch{owed};
        c.lock.lock();
        ++c.buffered;
        batch.owe(pipe_read, channel);
        c.lock.unlock();
        audit<true>(c, owed, v);
        expect(v.owed == 1 && v.counted == 0 && c.pending.load(), "an owed wake must defer the verdict");
    }
    audit<true>(c, owed, v);
    expect(v.counted == 1 && !c.pending.load(), "a wake owed and then lost was not counted");
}

} // namespace

int main()
{
    unit();
    lost();
    constexpr usize rounds = 20000;
    const auto benign = race<true, true>(rounds);
    const auto control = race<false, false>(rounds);
    std::printf(
        "benign windows=%llu owed=%llu counted=%llu; control windows=%llu counted=%llu\n",
        static_cast<unsigned long long>(benign.windows),
        static_cast<unsigned long long>(benign.owed),
        static_cast<unsigned long long>(benign.counted),
        static_cast<unsigned long long>(control.windows),
        static_cast<unsigned long long>(control.counted)
    );
    // Nothing was counted, although the auditor did land in the window and
    // found the wake owed there: the race is real and the marks decide. (A
    // window whose wake completed and settled between the auditor's pending
    // read and its owed read is neither owed nor counted: its completion
    // finds the wait already done.) Every deferred wait was then completed by
    // its producer's wake.
    expect(benign.windows > 0 && benign.owed > 0, "the auditor never landed in the benign window");
    expect(benign.counted == 0, "a wake on its way was counted");
    // The same producers without the marks: the auditor counts benign windows.
    expect(control.windows > 0 && control.counted > 0, "the control did not count the benign window");
    std::printf("OK_OWED_WAKES scope=model mode=%s checks=%d\n", smp::lock_debug_enabled ? "debug" : "release", checks);
    return 0;
}
